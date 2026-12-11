//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/signal_set.hpp>

#include <boost/corosio/delay.hpp>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <csignal>
#include <chrono>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>
#include <tuple>
#include <vector>

#include "context.hpp"
#include "test_suite.hpp"
#include "valgrind.hpp"

#if BOOST_COROSIO_POSIX
#include <boost/corosio/native/detail/posix/posix_signal_service.hpp>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#elif BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_signals.hpp>
#endif

namespace boost::corosio {

// Signal set tests
// Focus: construction, add/remove, wait, and cancellation
//
// Tests are templated on the context type to run with all available backends.

template<auto Backend>
struct signal_set_test
{
    // Construction and move semantics

    void testConstruction()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST_PASS();
    }

    void testConstructWithOneSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        BOOST_TEST_PASS();
    }

    void testConstructWithTwoSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT, SIGTERM);

        BOOST_TEST_PASS();
    }

    void testConstructWithThreeSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT, SIGTERM, SIGABRT);

        BOOST_TEST_PASS();
    }

    void testConstructFromExecutor()
    {
        io_context ioc(Backend);
        signal_set s(ioc.get_executor());

        BOOST_TEST_PASS();
    }

    void testConstructFromExecutorWithSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc.get_executor(), SIGINT, SIGTERM);

        BOOST_TEST_PASS();
    }

    void testMoveConstruct()
    {
        io_context ioc(Backend);
        signal_set s1(ioc, SIGINT);

        signal_set s2(std::move(s1));
        BOOST_TEST_PASS();
    }

    void testMoveAssign()
    {
        io_context ioc(Backend);
        signal_set s1(ioc, SIGINT);
        signal_set s2(ioc);

        s2 = std::move(s1);
        BOOST_TEST_PASS();
    }

    void testMoveAssignCrossContext()
    {
        io_context ioc1(Backend);
        io_context ioc2(Backend);
        signal_set s1(ioc1);
        signal_set s2(ioc2);

        s2 = std::move(s1);
        BOOST_TEST_PASS();
    }

    // Add/remove/clear tests

    void testAdd()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        auto result = s.add(SIGINT);
        BOOST_TEST(!result);
    }

    void testAddDuplicate()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(!s.add(SIGINT));
        auto result = s.add(SIGINT); // Should be no-op
        BOOST_TEST(!result);
    }

    void testAddInvalidSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        auto result = s.add(-1);
        BOOST_TEST(!!result);
    }

    void testAddInvalidLargeSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // A signal number above the service's table size returns
        // invalid_argument.
        BOOST_TEST(s.add(100000) == std::errc::invalid_argument);
    }

    void testRemoveInvalidSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(s.remove(-1) == std::errc::invalid_argument);
    }

    void testRemove()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(!s.add(SIGINT));
        auto result = s.remove(SIGINT);
        BOOST_TEST(!result);
    }

    void testRemoveNotPresent()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Removing signal not in set should be a no-op
        auto result = s.remove(SIGINT);
        BOOST_TEST(!result);
    }

    void testClear()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(!s.add(SIGINT));
        BOOST_TEST(!s.add(SIGTERM));
        BOOST_TEST(!s.clear());
    }

    void testClearEmpty()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(!s.clear()); // Should be no-op
    }

    // Async wait tests

    void testWaitWithSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        bool completed      = false;
        int received_signal = 0;
        std::error_code result_ec;

        auto wait_task = [](signal_set& s_ref, std::error_code& ec_out,
                            int& sig_out, bool& done_out) -> capy::task<> {
            auto [ec, signum] = co_await s_ref.wait();
            ec_out            = ec;
            sig_out           = signum;
            done_out          = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, result_ec, received_signal, completed));

        // Raise signal after a short delay
        auto raise_task = []() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(!result_ec);
        BOOST_TEST_EQ(received_signal, SIGINT);
    }

    void testWaitWithDifferentSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGTERM);

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            sig_out                            = signum;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, received_signal, completed));

        auto raise_task = []() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGTERM);
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGTERM);
    }

    // Cancellation tests

    void testCancel()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        bool completed = false;
        std::error_code result_ec;

        auto wait_task = [](signal_set& s_ref, std::error_code& ec_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            ec_out                             = ec;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(wait_task(s, result_ec, completed));

        auto cancel_task = [](signal_set& s_ref) -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            s_ref.cancel();
        };
        capy::run_async(ioc.get_executor())(cancel_task(s));

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    // cancel() affects only waits already pending; one issued before
    // the wait reaches the set leaves that wait to its signal.
    void testCancelBeforeWait()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        bool completed = false;
        std::error_code result_ec;
        int result_sig = 0;

        auto wait_task = [](signal_set& s_ref, std::error_code& ec_out,
                            int& sig_out, bool& done_out) -> capy::task<> {
            auto [ec, signum] = co_await s_ref.wait();
            ec_out            = ec;
            sig_out           = signum;
            done_out          = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, result_ec, result_sig, completed));

        // Cancel before io_context::run() — coroutine hasn't reached wait() yet
        s.cancel();
        std::raise(SIGINT);

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(!result_ec);
        BOOST_TEST_EQ(result_sig, SIGINT);
    }

    void testCancelNoWaiters()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        s.cancel(); // Should be no-op
        BOOST_TEST_PASS();
    }

    // Cancelling a parked wait completes it and nothing more: the next
    // wait must receive the next signal.
    void testCancelParkedWaitDoesNotCancelNext()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);
        std::error_code first;
        int second = 0;
        capy::run_async(ioc.get_executor())(
            [](signal_set& set, std::error_code& first_out,
               int& second_out) -> capy::task<> {
                auto [ec, signum] = co_await set.wait();
                std::ignore       = signum;
                first_out         = ec;
                std::raise(SIGINT);
                auto [ec2, signum2] = co_await set.wait();
                second_out          = ec2 ? -1 : signum2;
            }(s, first, second));
        ioc.poll(); // parks the first wait
        s.cancel();
        ioc.run();
        BOOST_TEST(first == capy::cond::canceled);
        BOOST_TEST_EQ(second, SIGINT);
    }

    void testCancelMultipleTimes()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        s.cancel();
        s.cancel();
        s.cancel();
        BOOST_TEST_PASS();
    }

    void testWaitWithPreStoppedToken()
    {
        // A wait() under a stop_token that's already in the requested state
        // completes with capy::error::canceled via the stop_requested branch.
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        src.request_stop();

        bool completed = false;
        std::error_code result_ec;

        auto wait_task = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            result_ec                          = ec;
            completed                          = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    void testMidWaitStopCancellation()
    {
        // A stop request that lands while the wait is already pending must
        // cancel it, the same as every other wait operation in the library.
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        bool completed = false;
        std::error_code result_ec;

        auto wait_task = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            result_ec                          = ec;
            completed                          = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

        // Delay so the wait is genuinely parked in the service before the
        // stop lands; a stop requested before wait() begins takes the
        // existing stop_requested() short-circuit instead, which
        // testWaitWithPreStoppedToken already covers.
        auto stop_task = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            src.request_stop();
            co_return;
        };
        capy::run_async(ioc.get_executor())(stop_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    void testStopAfterSignalDelivered()
    {
        // Review Focus 1: a stop firing after the wait already completed
        // must not poison the next wait on the same set. The poisoning
        // this guards against -- token_cancelled_ left true by a late
        // fire against waiting_ == false -- is only observable on a
        // SECOND wait, so this drives one after the late stop lands.
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        bool first_done          = false;
        std::error_code first_ec = capy::error::canceled;

        auto wait_task = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            first_ec                           = ec;
            first_done                         = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

        auto raise_task = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
            co_return;
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(first_done);
        BOOST_TEST(!first_ec);

        // Ordered after the first wait is observed complete, not after a
        // fixed delay: the callback is still armed here, so this is the
        // late fire against waiting_ == false.
        src.request_stop();

        // reset_token_cancel() must clear token_cancelled_ on the next
        // wait() rather than leaving it to poison this one.
        ioc.restart();
        std::error_code second_ec = capy::error::canceled;
        bool second_done          = false;

        auto second = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            second_ec                          = ec;
            second_done                        = true;
        };
        capy::run_async(ioc.get_executor())(second());

        auto raiser = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
            co_return;
        };
        capy::run_async(ioc.get_executor())(raiser());
        ioc.run();

        BOOST_TEST(second_done);
        BOOST_TEST(!second_ec);
    }

    // With two threads running the context, a signal raised while one
    // is blocked in the reactor must still be delivered after the other
    // re-arms the signal pipe.
    void testDeliveryWithTwoRunThreads()
    {
        io_context ioc(Backend, 2);
        signal_set s(ioc, SIGINT);
        constexpr int n = 200;
        std::atomic<int> got{0};

        capy::run_async(ioc.get_executor())(
            [](signal_set& s, std::atomic<int>& got) -> capy::task<> {
                for (int i = 0; i < n; ++i)
                {
                    auto [ec, signum] = co_await s.wait();
                    std::ignore       = signum;
                    if (ec)
                        co_return;
                    ++got;
                }
            }(s, got));

        std::thread t1([&] { ioc.run(); });
        std::thread t2([&] { ioc.run(); });
        int delivered = 0;
        for (int i = 0; i < n; ++i)
        {
            std::raise(SIGINT);
            // Bounds a hang, not a timing assertion.
            auto const until =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (got.load() <= i && std::chrono::steady_clock::now() < until)
                std::this_thread::yield();
            if (got.load() <= i)
                break;
            delivered = i + 1;
        }
        BOOST_TEST_EQ(delivered, n);
        s.cancel();
        ioc.stop();
        t1.join();
        t2.join();
    }

    void testWaitAgainAfterStopCancel()
    {
        // Review Focus 4: the token path must not set the sticky
        // `cancelled_` latch, so a second wait still works.
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        std::error_code first_ec;
        bool first_done = false;

        auto first = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            first_ec                           = ec;
            first_done                         = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(first());

        auto stopper = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            src.request_stop();
            co_return;
        };
        capy::run_async(ioc.get_executor())(stopper());
        ioc.run();

        BOOST_TEST(first_done);
        BOOST_TEST(first_ec == capy::cond::canceled);

        ioc.restart();
        std::error_code second_ec = capy::error::canceled;
        bool second_done          = false;

        auto second = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            second_ec                          = ec;
            second_done                        = true;
        };
        capy::run_async(ioc.get_executor())(second());

        auto raiser = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
            co_return;
        };
        capy::run_async(ioc.get_executor())(raiser());
        ioc.run();

        BOOST_TEST(second_done);
        BOOST_TEST(!second_ec);
    }

    void testNormalDeliveryWithLiveToken()
    {
        // Review Focus 5: arming a callback for a token that is never
        // requested must not disturb normal delivery.
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        bool completed            = false;
        std::error_code result_ec = capy::error::canceled;
        int got                   = 0;

        auto wait_task = [&]() -> capy::task<> {
            auto [ec, signum] = co_await s.wait();
            result_ec         = ec;
            got               = signum;
            completed         = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

        auto raiser = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
            co_return;
        };
        capy::run_async(ioc.get_executor())(raiser());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST(!result_ec);
        BOOST_TEST(got == SIGINT);
    }

    // A stop requested on another thread can claim a parked wait while
    // the context tears its signal sets down; the drain must still find
    // the wait the stop posts.
    void testStopRacingTeardown()
    {
        for (int round = 0; round < 200; ++round)
        {
            std::vector<std::stop_source> stops(8);
            std::atomic<bool> go{false};
            std::thread stopper;
            {
                io_context ioc(Backend);
                for (auto& src : stops)
                    capy::run_async(ioc.get_executor(), src.get_token())(
                        [](io_context& ioc) -> capy::task<> {
                            signal_set s(ioc, SIGINT);
                            std::ignore = co_await s.wait();
                        }(ioc));
                std::ignore = ioc.poll(); // parks every wait
                stopper     = std::thread([&] {
                    while (!go.load(std::memory_order_acquire))
                    {
                    }
                    for (auto& src : stops)
                        src.request_stop();
                });
                go.store(true, std::memory_order_release);
            }
            stopper.join();
        }
        BOOST_TEST_PASS();
    }

    void testDestroyWithArmedStopToken()
    {
        // Review Focus 3: destroying the set while a callback is armed
        // must not leave a dangling `this`. Under ASAN this is the test
        // that catches a missing disarm_stop().
        io_context ioc(Backend);
        std::stop_source src;
        bool completed = false;

        {
            signal_set s(ioc, SIGINT);

            auto wait_task = [&]() -> capy::task<> {
                [[maybe_unused]] auto [ec, signum] = co_await s.wait();
                completed                          = true;
            };
            capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

            auto canceller = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(10));
                s.cancel();
                co_return;
            };
            capy::run_async(ioc.get_executor())(canceller());
            ioc.run();
        }

        src.request_stop();
        BOOST_TEST(completed);
    }

    // The token_cancelled_ flag exists for a stop request that lands
    // between wait() arming the callback and start_wait taking the
    // service mutex; without it that wait parks forever. The window is
    // unreachable from the io thread, so drive request_stop() from a
    // second one. Whether any given iteration lands inside the window is
    // timing, so assert only what holds either way: the wait always
    // completes, and always with a cancellation.
    void testConcurrentStopRequestRace()
    {
        constexpr int iterations = 400;

        // Spin first: the window is nanoseconds wide and a yield
        // overshoots it. Yield after that so an oversubscribed machine
        // does not burn a timeslice per iteration. Bounded either way so
        // a regression still terminates.
        auto spin_until = [](std::atomic<bool> const& flag) {
            for (int spin = 0; spin < 10000; ++spin)
                if (flag.load(std::memory_order_acquire))
                    return;
            for (int n = 0; n < 100000; ++n)
            {
                if (flag.load(std::memory_order_acquire))
                    return;
                std::this_thread::yield();
            }
        };

        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        for (int i = 0; i < iterations; ++i)
        {
            std::stop_source src;
            std::atomic<bool> stopper_ready{false};
            std::atomic<bool> arming{false};
            bool completed            = false;
            std::error_code result_ec = capy::error::eof;

            auto wait_task = [&]() -> capy::task<> {
                // Hand off to an already-spinning stopper so thread
                // startup latency does not swamp the stagger below.
                spin_until(stopper_ready);
                arming.store(true, std::memory_order_release);
                [[maybe_unused]] auto [ec, signum] = co_await s.wait();
                result_ec                          = ec;
                completed                          = true;
            };
            capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

            std::thread stopper([&] {
                stopper_ready.store(true, std::memory_order_release);
                spin_until(arming);
                // Walk the offset across iterations: a fixed delay would
                // sit on the same side of the window every time.
                for (int spin = i % 256; spin > 0; --spin)
                    std::ignore = arming.load(std::memory_order_relaxed);
                src.request_stop();
            });

            ioc.restart();
            // Bounded so a lost wakeup is the red assertion below rather
            // than a suite timeout.
            std::ignore = ioc.run_for(std::chrono::seconds(5));
            stopper.join();

            BOOST_TEST(completed);
            BOOST_TEST(result_ec == capy::cond::canceled);
            if (!completed)
                return; // a wait still parked would hang every iteration after
        }
    }

    // A stop request made on another thread completes the parked wait,
    // but the waiter resumes on a thread running the context, never
    // inline on the thread that called request_stop().
    void testStopFromOtherThreadResumesOnContext()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::stop_source src;
        std::atomic<bool> parked{false};
        bool completed            = false;
        std::error_code result_ec = capy::error::eof;
        std::thread::id resumed_on;
        auto const run_thread = std::this_thread::get_id();

        auto wait_task = [&]() -> capy::task<> {
            parked.store(true, std::memory_order_release);
            [[maybe_unused]] auto [ec, signum] = co_await s.wait();
            resumed_on = std::this_thread::get_id();
            result_ec  = ec;
            completed  = true;
        };
        capy::run_async(ioc.get_executor(), src.get_token())(wait_task());

        std::thread stopper([&] {
            while (!parked.load(std::memory_order_acquire))
                std::this_thread::yield();
            // Give the wait time to park so the stop takes the
            // cancel-a-parked-wait path rather than the pre-park one.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            src.request_stop();
        });

        // Bounded so a lost wakeup is a red assertion, not a hang.
        std::ignore = ioc.run_for(std::chrono::seconds(5));
        stopper.join();

        BOOST_TEST(completed);
        BOOST_TEST(result_ec == capy::cond::canceled);
        BOOST_TEST(resumed_on == run_thread);
    }

    void testShutdownWithPendingSignalSet()
    {
        // A set destroyed in the documented order gives its registrations
        // back through destroy(), so the service's shutdown finds an
        // empty impl_list_ here; the walk itself is reached by
        // testShutdownReleasesRegistration below.
        [[maybe_unused]] int destroyed = 0;

        {
            io_context ioc(Backend);
            [[maybe_unused]] signal_set s(ioc, SIGINT, SIGTERM);
        }
        BOOST_TEST_PASS();
    }

    // A wait still parked when its context is torn down is destroyed,
    // not resumed, even when a frame destroyed during the teardown owns
    // the set and its destructor cancels the wait. Only IOCP can fail
    // this: it resumes a cancelled wait inline, where POSIX posts it to a
    // scheduler that has already drained.
    void testTeardownDoesNotResumeParkedWait()
    {
        bool resumed = false;
        {
            io_context ioc(Backend);
            auto owner = [](io_context& c, bool& r) -> capy::task<> {
                signal_set s(c, SIGINT);
                capy::run_async(c.get_executor())(
                    [](signal_set& set, bool& out) -> capy::task<> {
                        std::ignore = co_await set.wait();
                        out         = true;
                    }(s, r));
                std::ignore = co_await corosio::delay(std::chrono::hours(1));
            };
            capy::run_async(ioc.get_executor())(owner(ioc, resumed));
            std::ignore = ioc.poll(); // owner parks on the delay, waiter on s
            BOOST_TEST(!resumed);
        }
        BOOST_TEST(!resumed);
    }

    // The process signal table outlives every io_context, so a set still
    // registered when its context shuts down -- which a frame parked in
    // wait() is the only way to arrange -- has to hand the registration
    // back there: a stale entry keeps the signal installed with the old
    // flags and refuses the next add() of it.
    void testShutdownReleasesRegistration()
    {
#if BOOST_COROSIO_POSIX
        constexpr auto parked_flags = signal_set::restart;
        constexpr auto reuse_flags  = signal_set::no_defer;
#else
        constexpr auto parked_flags = signal_set::none;
        constexpr auto reuse_flags  = signal_set::none;
#endif
        bool resumed = false;
        {
            io_context ioc(Backend);
            auto keeper = [&]() -> capy::task<> {
                signal_set sig(ioc);
                BOOST_TEST(!sig.add(SIGINT, parked_flags));
                std::ignore = co_await sig.wait();
                resumed     = true;
            };
            capy::run_async(ioc.get_executor())(keeper());
            // Exactly one handler, the coroutine start: anything else
            // would leave the wait unparked and the set unregistered by
            // the time the context is destroyed.
            BOOST_TEST(ioc.run_one() == 1);
        }
        BOOST_TEST(!resumed);

        io_context ioc(Backend);
        signal_set s(ioc);
        auto add_ec = s.add(SIGINT, reuse_flags);
        BOOST_TEST(!add_ec);
        // Raising with no handler installed would kill the process.
        if (add_ec)
            return;

        // Raised before the wait starts, so nothing here is timed.
        std::raise(SIGINT);

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            auto [ec, signum] = co_await s_ref.wait();
            sig_out           = signum;
            done_out          = !ec;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, received_signal, completed));

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGINT);
    }

    // The walk gives back one entry, not the signal: with a second
    // context registered on SIGINT the disposition has to survive the
    // first context's teardown, and the survivor has to keep receiving.
    void testShutdownKeepsOtherContextRegistered()
    {
        io_context survivor(Backend);
        signal_set kept(survivor);
        BOOST_TEST(!kept.add(SIGINT));

        bool resumed = false;
        {
            io_context ioc(Backend);
            auto keeper = [&]() -> capy::task<> {
                signal_set sig(ioc);
                BOOST_TEST(!sig.add(SIGINT));
                std::ignore = co_await sig.wait();
                resumed     = true;
            };
            capy::run_async(ioc.get_executor())(keeper());
            BOOST_TEST(ioc.run_one() == 1);
        }
        BOOST_TEST(!resumed);

#if BOOST_COROSIO_POSIX
        // A disposition restored out from under the survivor would make
        // the raise below kill the process, so say so as a failure.
        struct sigaction cur = {};
        BOOST_TEST(::sigaction(SIGINT, nullptr, &cur) == 0);
        BOOST_TEST(cur.sa_handler != SIG_DFL);
        if (cur.sa_handler == SIG_DFL)
            return;
#endif

        // Raised before the wait starts, so nothing here is timed.
        std::raise(SIGINT);

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            auto [ec, signum] = co_await s_ref.wait();
            sig_out           = signum;
            done_out          = !ec;
        };
        capy::run_async(survivor.get_executor())(
            wait_task(kept, received_signal, completed));

        survivor.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGINT);
    }

    // Multiple signal set tests

    void testMultipleSignalSetsOnSameSignal()
    {
        io_context ioc(Backend);
        signal_set s1(ioc, SIGINT);
        signal_set s2(ioc, SIGINT);

        bool s1_completed = false;
        bool s2_completed = false;
        int s1_signal     = 0;
        int s2_signal     = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            sig_out                            = signum;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s1, s1_signal, s1_completed));
        capy::run_async(ioc.get_executor())(
            wait_task(s2, s2_signal, s2_completed));

        auto raise_task = []() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(s1_completed);
        BOOST_TEST(s2_completed);
        BOOST_TEST_EQ(s1_signal, SIGINT);
        BOOST_TEST_EQ(s2_signal, SIGINT);
    }

    void testSignalSetWithMultipleSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT, SIGTERM);

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            sig_out                            = signum;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, received_signal, completed));

        // Raise SIGTERM (not SIGINT)
        auto raise_task = []() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGTERM);
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGTERM);
    }

    // Queued signal tests

    void testQueuedSignal()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        // Raise signal before starting wait
        std::raise(SIGINT);

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            sig_out                            = signum;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, received_signal, completed));

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGINT);
    }

    // Sequential wait tests

    void testSequentialWaits()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        int wait_count = 0;

        auto task = [](signal_set& s_ref, int& count_out) -> capy::task<> {
            // First wait
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(5));
            std::raise(SIGINT);

            auto [ec1, sig1] = co_await s_ref.wait();
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(sig1, SIGINT);
            ++count_out;

            // Second wait
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(5));
            std::raise(SIGINT);

            auto [ec2, sig2] = co_await s_ref.wait();
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(sig2, SIGINT);
            ++count_out;
        };
        capy::run_async(ioc.get_executor())(task(s, wait_count));

        ioc.run();
        BOOST_TEST_EQ(wait_count, 2);
    }

    // Async-signal-safety / self-pipe regression tests
    //
    // Signals are delivered via a self-pipe: the handler only write()s the
    // signal number to a pipe and the event loop drains it. These exercise
    // the drain path repeatedly to catch a broken re-arm (io_uring multishot),
    // failure to re-park (epoll/kqueue edge-triggered), or a missed drain
    // (select level-triggered).

    void testManySequentialSignalCycles()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        constexpr int cycles = 100;
        int delivered        = 0;

        auto task = [](signal_set& s_ref, int& count_out) -> capy::task<> {
            for (int i = 0; i < cycles; ++i)
            {
                std::raise(SIGINT);
                auto [ec, signum] = co_await s_ref.wait();
                BOOST_TEST(!ec);
                BOOST_TEST_EQ(signum, SIGINT);
                ++count_out;
            }
        };
        capy::run_async(ioc.get_executor())(task(s, delivered));

        ioc.run();
        BOOST_TEST_EQ(delivered, cycles);
    }

    // A signal that arrives while a coroutine is NOT waiting must still be
    // delivered on the next wait(). Repeat to exercise the queued path (the
    // undelivered counter) alongside the self-pipe drain across many cycles.
    void testInterleavedQueuedAndWaitedSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        int delivered = 0;

        auto task = [](signal_set& s_ref, int& count_out) -> capy::task<> {
            for (int i = 0; i < 20; ++i)
            {
                // Raise before waiting: exercises the queued (undelivered)
                // path where deliver_signal runs with no waiter registered.
                std::raise(SIGINT);
                auto [ec1, sig1] = co_await s_ref.wait();
                BOOST_TEST(!ec1);
                BOOST_TEST_EQ(sig1, SIGINT);
                ++count_out;

                // Raise after a delay while waiting: exercises the live-waiter
                // path where the drain posts a completion.
                std::ignore = co_await delay(std::chrono::milliseconds(1));
                std::raise(SIGINT);
                auto [ec2, sig2] = co_await s_ref.wait();
                BOOST_TEST(!ec2);
                BOOST_TEST_EQ(sig2, SIGINT);
                ++count_out;
            }
        };
        capy::run_async(ioc.get_executor())(task(s, delivered));

        ioc.run();
        BOOST_TEST_EQ(delivered, 40);
    }

    // `results` tests

    void testResultsSuccess()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        bool result_ok = false;

        auto task = [](signal_set& s_ref, bool& ok_out) -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(5));
            std::raise(SIGINT);

            auto result = co_await s_ref.wait();
            ok_out      = !std::get<0>(result);
        };
        capy::run_async(ioc.get_executor())(task(s, result_ok));

        ioc.run();
        BOOST_TEST(result_ok);
    }

    void testResultsCanceled()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        bool result_ok = true;
        std::error_code result_ec;

        auto wait_task = [](signal_set& s_ref, bool& ok_out,
                            std::error_code& ec_out) -> capy::task<> {
            auto result = co_await s_ref.wait();
            ok_out      = !std::get<0>(result);
            ec_out      = std::get<0>(result);
        };
        capy::run_async(ioc.get_executor())(wait_task(s, result_ok, result_ec));

        auto cancel_task = [](signal_set& s_ref) -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            s_ref.cancel();
        };
        capy::run_async(ioc.get_executor())(cancel_task(s));

        ioc.run();
        BOOST_TEST(!result_ok);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    void testResultsStructuredBinding()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        std::error_code captured_ec;
        int captured_signal = 0;

        auto task = [](signal_set& s_ref, std::error_code& ec_out,
                       int& sig_out) -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(5));
            std::raise(SIGINT);

            auto [ec, signum] = co_await s_ref.wait();
            ec_out            = ec;
            sig_out           = signum;
        };
        capy::run_async(ioc.get_executor())(
            task(s, captured_ec, captured_signal));

        ioc.run();
        BOOST_TEST(!captured_ec);
        BOOST_TEST_EQ(captured_signal, SIGINT);
    }

    // Signal flags tests (cross-platform)

    void testFlagsBitwiseOperations()
    {
        // Test OR
        auto combined = signal_set::restart | signal_set::no_defer;
        BOOST_TEST((combined & signal_set::restart) != signal_set::none);
        BOOST_TEST((combined & signal_set::no_defer) != signal_set::none);
        BOOST_TEST((combined & signal_set::no_child_stop) == signal_set::none);

        // Test compound assignment
        auto flags = signal_set::none;
        flags |= signal_set::restart;
        BOOST_TEST((flags & signal_set::restart) != signal_set::none);

        // Test NOT
        auto all_but_restart = ~signal_set::restart;
        BOOST_TEST((all_but_restart & signal_set::restart) == signal_set::none);
    }

    void testAddWithNoneFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with none (default behavior) - works on all platforms
        auto result = s.add(SIGINT, signal_set::none);
        BOOST_TEST(!result);
    }

    void testAddWithDontCareFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with dont_care - works on all platforms
        auto result = s.add(SIGINT, signal_set::dont_care);
        BOOST_TEST(!result);
    }

    void testRemoveOneOfTwoSignals()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        BOOST_TEST(!s.add(SIGINT));
        BOOST_TEST(!s.add(SIGTERM));
        // Removing the higher signal number walks the sorted per-set
        // list past the lower one.
        BOOST_TEST(!s.remove(SIGTERM));
        BOOST_TEST(!s.remove(SIGINT));
    }

    void testTwoSetsSameSignalRemoveInBothOrders()
    {
        io_context ioc(Backend);
        {
            signal_set s1(ioc), s2(ioc);
            BOOST_TEST(!s1.add(SIGINT));
            BOOST_TEST(!s2.add(SIGINT));
            BOOST_TEST(!s1.remove(SIGINT));
            BOOST_TEST(!s2.remove(SIGINT));
        }
        {
            signal_set s1(ioc), s2(ioc);
            BOOST_TEST(!s1.add(SIGINT));
            BOOST_TEST(!s2.add(SIGINT));
            BOOST_TEST(!s2.remove(SIGINT));
            BOOST_TEST(!s1.remove(SIGINT));
        }
        {
            // clear() walks the same per-signal table links.
            signal_set s1(ioc), s2(ioc);
            BOOST_TEST(!s1.add(SIGINT));
            BOOST_TEST(!s2.add(SIGINT));
            BOOST_TEST(!s1.clear());
            BOOST_TEST(!s2.clear());
        }
    }

    void testSignalDeliveredBeforeWait()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Two sets on one signal, only one waiting: delivery posts to
        // the waiter and queues on the idle registration, whose later
        // wait must consume the queued signal immediately.
        signal_set s1(ioc), s2(ioc);
        BOOST_TEST(!s1.add(SIGINT));
        BOOST_TEST(!s2.add(SIGINT));

        int got1   = 0;
        auto wait1 = [&]() -> capy::task<> {
            auto [ec, sig] = co_await s1.wait();
            if (!ec)
                got1 = sig;
        };
        capy::run_async(ex)(wait1());
        std::raise(SIGINT);
        ioc.run();
        ioc.restart();
        BOOST_TEST_EQ(got1, SIGINT);

        int got2   = 0;
        auto wait2 = [&]() -> capy::task<> {
            auto [ec, sig] = co_await s2.wait();
            if (!ec)
                got2 = sig;
        };
        capy::run_async(ex)(wait2());
        ioc.run();

        BOOST_TEST_EQ(got2, SIGINT);
    }

    void testTwoServicesDestroyInBothOrders()
    {
        // Two io_contexts give the process-wide service list two
        // entries; destroying them in each order exercises both
        // unlink shapes. Each set dies before its own context.
        {
            std::optional<io_context> a(std::in_place, Backend);
            std::optional<io_context> b(std::in_place, Backend);
            std::optional<signal_set> sa(std::in_place, *a);
            std::optional<signal_set> sb(std::in_place, *b);
            BOOST_TEST(!sa->add(SIGINT));
            BOOST_TEST(!sb->add(SIGINT));
            sa.reset();
            a.reset();
            sb.reset();
            b.reset();
        }
        {
            std::optional<io_context> a(std::in_place, Backend);
            std::optional<io_context> b(std::in_place, Backend);
            std::optional<signal_set> sa(std::in_place, *a);
            std::optional<signal_set> sb(std::in_place, *b);
            BOOST_TEST(!sa->add(SIGINT));
            BOOST_TEST(!sb->add(SIGINT));
            sb.reset();
            b.reset();
            sa.reset();
            a.reset();
        }
    }

#if BOOST_COROSIO_POSIX
    // A signal sent to a forked child must not land in the pipe the
    // parent drains: the parent would report a signal it never got.
    // The child's pipe keeps the inherited descriptor numbers.
    void testForkedChildSignalStaysInChild()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGUSR1);
        auto* state           = detail::posix_signal_detail::get_signal_state();
        int const parent_read = state->read_fd;
        // The pipe is process-wide; an earlier test may have left
        // records in it.
        for (int sig; ::read(parent_read, &sig, sizeof(sig)) > 0;)
        {
        }

        pid_t const pid = ::fork();
        if (pid == 0)
        {
            ::raise(SIGUSR1);
            int sig = 0;
            bool const ok = state->read_fd == parent_read &&
                ::read(parent_read, &sig, sizeof(sig)) == sizeof(sig) &&
                sig == SIGUSR1;
            ::_exit(ok ? 0 : 1);
        }
        BOOST_TEST(pid > 0);
        int status = 0;
        BOOST_TEST(::waitpid(pid, &status, 0) == pid);
        BOOST_TEST(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        pollfd pfd{parent_read, POLLIN, 0};
        BOOST_TEST_EQ(::poll(&pfd, 1, 0), 0);
    }

    // Signal flags tests (POSIX only)
    // Windows returns operation_not_supported for
    // flags other than none/dont_care

    void testAddWithChildAndResetFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Never raised here: only the sigaction flag translation is
        // under test.
        BOOST_TEST(!s.add(
            SIGCHLD, signal_set::no_child_stop | signal_set::no_child_wait));
        BOOST_TEST(!s.remove(SIGCHLD));

        signal_set r(ioc);
        BOOST_TEST(!r.add(SIGWINCH, signal_set::reset_handler));
        BOOST_TEST(!r.remove(SIGWINCH));
    }

    void testAddWithFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with restart flag
        auto result = s.add(SIGINT, signal_set::restart);
        BOOST_TEST(!result);
    }

    void testAddWithMultipleFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with combined flags
        auto result = s.add(SIGINT, signal_set::restart | signal_set::no_defer);
        BOOST_TEST(!result);
    }

    void testAddSameSignalSameFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal twice with same flags (should be no-op)
        BOOST_TEST(!s.add(SIGINT, signal_set::restart));
        BOOST_TEST(!s.add(SIGINT, signal_set::restart));
    }

    void testAddSameSignalDifferentFlags()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with one flag, then try to add with different flag
        BOOST_TEST(!s.add(SIGINT, signal_set::restart));
        auto result = s.add(SIGINT, signal_set::no_defer);
        BOOST_TEST(!!result); // Should fail due to flag mismatch
    }

    void testAddSameSignalWithDontCare()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with specific flags, then add with dont_care
        BOOST_TEST(!s.add(SIGINT, signal_set::restart));
        auto result = s.add(SIGINT, signal_set::dont_care);
        BOOST_TEST(!result); // Should succeed with dont_care
    }

    void testAddSameSignalDontCareFirst()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with dont_care, then add with specific flags
        BOOST_TEST(!s.add(SIGINT, signal_set::dont_care));
        auto result = s.add(SIGINT, signal_set::restart);
        BOOST_TEST(!result); // Should succeed
    }

    void testMultipleSetsCompatibleFlags()
    {
        io_context ioc(Backend);
        signal_set s1(ioc);
        signal_set s2(ioc);

        // Both sets add same signal with same flags
        BOOST_TEST(!s1.add(SIGINT, signal_set::restart));
        BOOST_TEST(!s2.add(SIGINT, signal_set::restart));
    }

    void testMultipleSetsIncompatibleFlags()
    {
        io_context ioc(Backend);
        signal_set s1(ioc);
        signal_set s2(ioc);

        // First set adds with one flag
        BOOST_TEST(!s1.add(SIGINT, signal_set::restart));
        // Second set tries to add with different flag
        auto result = s2.add(SIGINT, signal_set::no_defer);
        BOOST_TEST(result == std::errc::invalid_argument);
    }

    void testMultipleSetsWithDontCare()
    {
        io_context ioc(Backend);
        signal_set s1(ioc);
        signal_set s2(ioc);

        // First set adds with specific flags
        BOOST_TEST(!s1.add(SIGINT, signal_set::restart));
        // Second set adds with dont_care
        BOOST_TEST(!s2.add(SIGINT, signal_set::dont_care));
    }

    void testWaitWithFlagsWorks()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Add signal with restart flag and verify wait still works
        BOOST_TEST(!s.add(SIGINT, signal_set::restart));

        bool completed      = false;
        int received_signal = 0;

        auto wait_task = [](signal_set& s_ref, int& sig_out,
                            bool& done_out) -> capy::task<> {
            [[maybe_unused]] auto [ec, signum] = co_await s_ref.wait();
            sig_out                            = signum;
            done_out                           = true;
        };
        capy::run_async(ioc.get_executor())(
            wait_task(s, received_signal, completed));

        auto raise_task = []() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            std::raise(SIGINT);
        };
        capy::run_async(ioc.get_executor())(raise_task());

        ioc.run();
        BOOST_TEST(completed);
        BOOST_TEST_EQ(received_signal, SIGINT);
    }

    void testDontCareUpgradesToConcreteFlags()
    {
        io_context ioc(Backend);
        signal_set s1(ioc);
        signal_set s2(ioc);
        signal_set s3(ioc);

        BOOST_TEST(!s1.add(SIGUSR1, signal_set::dont_care));
        BOOST_TEST(!s2.add(SIGUSR1, signal_set::restart));

        // SA_RESTART must now be active on the installed sigaction.
        struct sigaction current = {};
        BOOST_TEST_EQ(::sigaction(SIGUSR1, nullptr, &current), 0);
        BOOST_TEST((current.sa_flags & SA_RESTART) != 0);

        // A third set requesting incompatible concrete flags must fail.
        auto ec = s3.add(SIGUSR1, signal_set::none);
        BOOST_TEST(ec == std::errc::invalid_argument);
    }

#ifdef SIGRTMAX
    void testAddSigrtmax()
    {
        // Valgrind reserves SIGRTMAX (SIGRT32) internally and ignores sigaction.
        if (test::running_under_valgrind())
            return;
        io_context ioc(Backend);
        signal_set s(ioc);
        BOOST_TEST(!s.add(SIGRTMAX));
        BOOST_TEST(!s.remove(SIGRTMAX));
    }
#endif

#else // !BOOST_COROSIO_POSIX
    // Signal flags tests (Windows only)

    void testFlagsNotSupportedOnWindows()
    {
        io_context ioc(Backend);
        signal_set s(ioc);

        // Windows returns operation_not_supported for actual flags
        auto result = s.add(SIGINT, signal_set::restart);
        BOOST_TEST(!!result);
        BOOST_TEST(result == std::errc::operation_not_supported);
    }

    // Issue #454: corosio_signal_handler must not re-install itself after
    // registration_count drops to 0.
    void testSignalHandlerNotReinstalledAfterRemove()
    {
        // Deterministic check: an in-flight invocation of the installed
        // handler after the last registration has been removed must leave
        // SIG_DFL in place.
        {
            io_context ioc(Backend);
            signal_set s(ioc);
            BOOST_TEST(!s.add(SIGINT));

            auto handler = std::signal(SIGINT, SIG_DFL);
            BOOST_TEST(handler != SIG_DFL);
            BOOST_TEST(handler != SIG_ERR);
            if (handler != SIG_DFL && handler != SIG_ERR)
            {
                std::signal(SIGINT, handler);
                BOOST_TEST(!s.remove(SIGINT));

                // Simulate an in-flight signal handler completing after
                // remove() has already restored SIG_DFL.
                handler(SIGINT);

                auto after = std::signal(SIGINT, SIG_DFL);
                BOOST_TEST(after == SIG_DFL);
            }
        }

        // Concurrent check: a woken coroutine removing the last signal_set
        // registration on the io_context thread while std::raise() is still
        // returning from corosio_signal_handler must leave SIG_DFL in place.
        for (int i = 0; i < 200; ++i)
        {
            io_context ioc(Backend);
            signal_set s(ioc, SIGINT);
            std::atomic<bool> waiting{false};
            std::atomic<bool> removed{false};

            auto task = [&]() -> capy::task<> {
                waiting.store(true, std::memory_order_release);
                auto [ec, sig] = co_await s.wait();
                std::ignore    = ec;
                std::ignore    = sig;
                std::ignore    = s.remove(SIGINT);
                removed.store(true, std::memory_order_release);
            };
            capy::run_async(ioc.get_executor())(task());

            std::thread runner([&] { ioc.run(); });

            while (!waiting.load(std::memory_order_acquire))
                std::this_thread::yield();

            // Raise from this thread while runner thread is parked in IOCP;
            // runner can wake and call s.remove(SIGINT) before std::raise()
            // returns from corosio_signal_handler.
            std::raise(SIGINT);

            runner.join();
            BOOST_TEST(removed.load(std::memory_order_acquire));

            auto after = std::signal(SIGINT, SIG_DFL);
            if (!BOOST_TEST(after == SIG_DFL))
                break;
        }
    }

#endif // BOOST_COROSIO_POSIX

    // A wait that completes from an already-queued signal posts its
    // completion. Destroying the set before that completion runs must
    // neither lose it nor let it reach a set created afterwards.
    void testDestroyWithQueuedSignalCompletion()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Keeps the context from running out of work between polls.
        std::stop_source keep;
        capy::run_async(ex, keep.get_token())([]() -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::hours(1));
        }());

        int resumed = 0;
        {
            signal_set s(ioc, SIGINT);
            std::raise(SIGINT);
            ioc.restart();
            std::ignore = ioc.poll(); // record the signal on the set

            capy::run_async(ex)(
                [](signal_set& set, int& count) -> capy::task<> {
                    std::ignore = co_await set.wait();
                    ++count;
                }(s, resumed));
            // Start the coroutine only: its wait finds the recorded
            // signal and queues the completion.
            ioc.restart();
            BOOST_TEST_EQ(ioc.poll_one(), 1u);
            BOOST_TEST_EQ(resumed, 0); // completion queued, not yet run
        }

        // A new set whose wait starts before the queued completion runs
        // must not receive it. The wait is started on this thread, ahead
        // of that completion in the queue.
        int resumed2 = 0;
        signal_set s2(ioc, SIGTERM);
        auto waiter = [](signal_set& set, int& count) -> capy::task<> {
            std::ignore = co_await set.wait();
            ++count;
        };
        capy::chain_state chain;
        capy::await_context env{ex, std::stop_token{}, nullptr, &chain};
        std::optional<capy::task<>> parked;
        parked.emplace(waiter(s2, resumed2));
        chain.bind(parked->handle(), ex);
        parked->await_suspend(std::noop_coroutine(), &env).resume();

        ioc.restart();
        std::ignore = ioc.poll();
        BOOST_TEST_EQ(resumed, 1);
        BOOST_TEST_EQ(resumed2, 0);
        s2.cancel();

        // Bounds a hang, not a timing assertion.
        keep.request_stop();
        ioc.restart();
        while (ioc.run_one_for(std::chrono::seconds(5)) != 0)
        {
        }
        BOOST_TEST_EQ(resumed2, 1);
    }

    // Service shutdown() must balance the work_started() recorded by
    // start_wait() for every parked waiter.
    void testShutdownReleasesWork()
    {
        io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        capy::run_async(ioc.get_executor())(
            [](signal_set& set) -> capy::task<> {
                std::ignore = co_await set.wait();
            }(s));
        std::ignore = ioc.poll(); // parks the wait (outstanding_work_ == 1)
        BOOST_TEST(!ioc.stopped());

#if BOOST_COROSIO_POSIX
        ioc.use_service<detail::posix_signal_service>().shutdown();
#elif BOOST_COROSIO_HAS_IOCP
        ioc.use_service<detail::win_signals>().shutdown();
#endif
        // Drain any abandon trampoline posted by run_async so only
        // start_wait()'s work credit could keep the context alive.
        std::ignore = ioc.poll();
        BOOST_TEST(ioc.stopped());
    }

    // Draining a queued signal_op via scheduler shutdown (signal_op::destroy())
    // must balance the work_started() from start_wait().
    void testSignalOpDestroyReleasesWork()
    {
        struct test_io_context : io_context
        {
            using io_context::io_context;
            using execution_context::shutdown;
        };

        test_io_context ioc(Backend);
        signal_set s(ioc, SIGINT);

        capy::run_async(ioc.get_executor())(
            [](signal_set& set) -> capy::task<> {
                std::ignore = co_await set.wait();
            }(s));
        std::ignore = ioc.poll(); // parks the wait (outstanding_work_ == 1)
        BOOST_TEST(!ioc.stopped());

        // Deliver directly so pending_op_ is queued without running it yet
        // (outstanding_work_ == 2: +1 from start_wait, +1 from post).
#if BOOST_COROSIO_POSIX
        detail::posix_signal_service::deliver_signal(SIGINT);
#elif BOOST_COROSIO_HAS_IOCP
        detail::win_signals::deliver_signal(SIGINT);
#endif
        // Balance the post()'s work_started so only start_wait()'s credit
        // remains; destroy_queued() -> signal_op::destroy() must release it.
        ioc.get_executor().on_work_finished();
        BOOST_TEST(!ioc.stopped());

        ioc.shutdown();
        BOOST_TEST(ioc.stopped());
    }

    // cancel() must post the cancelled wait outside mutex_ so an inline
    // executor resuming into signal_set methods does not deadlock.
    void testCancelledWaitPostsOutsideMutex()
    {
        struct inline_executor
        {
            io_context* ctx_;

            bool operator==(inline_executor const& o) const noexcept
            {
                return ctx_ == o.ctx_;
            }

            io_context& context() const noexcept
            {
                return *ctx_;
            }

            void on_work_started() const noexcept {}
            void on_work_finished() const noexcept {}

            std::coroutine_handle<> dispatch(capy::coro_chain&& c) const noexcept
            {
                return c.release_handle();
            }

            void post(capy::work_item&& w) const
            {
                w.resume();
            }
        };

        auto done = std::make_shared<std::atomic<bool>>(false);
        auto ok   = std::make_shared<std::atomic<bool>>(false);

        std::thread worker([done, ok] {
            auto ioc = std::make_shared<io_context>(Backend);
            auto s   = std::make_shared<signal_set>(*ioc, SIGINT);

            bool reentered = false;
            inline_executor ex{ioc.get()};
            capy::run_async(ex)(
                [](signal_set& set, bool& flag) -> capy::task<> {
                    auto [ec, sig] = co_await set.wait();
                    std::ignore    = sig;
                    if (ec == capy::cond::canceled)
                    {
                        // Acquires signal service mutex_ on the same thread.
                        set.cancel();
                        flag = true;
                    }
                }(*s, reentered));
            // The wait parked; cancelling it resumes the task inline.
            s->cancel();

            ok->store(reentered, std::memory_order_release);
            done->store(true, std::memory_order_release);
        });

        auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(500);
        while (!done->load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        if (done->load(std::memory_order_acquire))
            worker.join();
        else
            worker.detach();

        BOOST_TEST(done->load(std::memory_order_acquire));
        BOOST_TEST(ok->load(std::memory_order_acquire));
    }

    // stop_cb_ must be disarmed as soon as a wait completes, is cancelled,
    // or the service shuts down -- not retained until the next wait or dtor.
    void testStopCallbackDisarmedAfterCompletion()
    {
        struct probe_signal_set : signal_set
        {
            using signal_set::signal_set;
#if BOOST_COROSIO_POSIX
            using impl_type = detail::posix_signal;
#elif BOOST_COROSIO_HAS_IOCP
            using impl_type = detail::win_signal;
#endif
            bool stop_armed() const noexcept
            {
                return static_cast<impl_type const*>(h_.get())->stop_armed();
            }
        };

        // 1. Normal signal delivery
        {
            io_context ioc(Backend);
            probe_signal_set s(ioc, SIGINT);
            std::stop_source src;
            bool done = false;

            capy::run_async(ioc.get_executor(), src.get_token())(
                [](probe_signal_set& set, bool& flag) -> capy::task<> {
                    auto [ec, sig] = co_await set.wait();
                    BOOST_TEST(!ec);
                    BOOST_TEST_EQ(sig, SIGINT);
                    BOOST_TEST(!set.stop_armed());
                    flag = true;
                }(s, done));
            std::ignore = ioc.poll();
            BOOST_TEST(s.stop_armed());

            std::raise(SIGINT);
            ioc.run();
            BOOST_TEST(done);
            BOOST_TEST(!s.stop_armed());
        }

        // 2. Explicit cancel() while parked
        {
            io_context ioc(Backend);
            probe_signal_set s(ioc, SIGINT);
            std::stop_source src;
            bool done = false;

            capy::run_async(ioc.get_executor(), src.get_token())(
                [](probe_signal_set& set, bool& flag) -> capy::task<> {
                    auto [ec, sig] = co_await set.wait();
                    std::ignore    = sig;
                    BOOST_TEST(ec == capy::cond::canceled);
                    BOOST_TEST(!set.stop_armed());
                    flag = true;
                }(s, done));
            std::ignore = ioc.poll();
            BOOST_TEST(s.stop_armed());

            s.cancel();
            BOOST_TEST(!s.stop_armed());
            ioc.run();
            BOOST_TEST(done);
        }

        // 3. Queued signal immediate completion
        {
            io_context ioc(Backend);
            probe_signal_set s(ioc, SIGINT);
            std::stop_source src;
            bool done = false;

            std::raise(SIGINT);
            std::ignore = ioc.poll();
            ioc.restart();

            capy::run_async(ioc.get_executor(), src.get_token())(
                [](probe_signal_set& set, bool& flag) -> capy::task<> {
                    auto [ec, sig] = co_await set.wait();
                    BOOST_TEST(!ec);
                    BOOST_TEST_EQ(sig, SIGINT);
                    BOOST_TEST(!set.stop_armed());
                    flag = true;
                }(s, done));
            ioc.run();
            BOOST_TEST(done);
            BOOST_TEST(!s.stop_armed());
        }

        // 4. Service shutdown() while parked
        {
            io_context ioc(Backend);
            probe_signal_set s(ioc, SIGINT);
            std::stop_source src;

            capy::run_async(ioc.get_executor(), src.get_token())(
                [](probe_signal_set& set) -> capy::task<> {
                    std::ignore = co_await set.wait();
                }(s));
            std::ignore = ioc.poll();
            BOOST_TEST(s.stop_armed());

#if BOOST_COROSIO_POSIX
            ioc.use_service<detail::posix_signal_service>().shutdown();
#elif BOOST_COROSIO_HAS_IOCP
            ioc.use_service<detail::win_signals>().shutdown();
#endif
            BOOST_TEST(!s.stop_armed());
        }
    }

    void run()
    {
#if BOOST_COROSIO_POSIX
        testForkedChildSignalStaysInChild();
#endif
        // Construction and move semantics
        testDeliveryWithTwoRunThreads();
        testConstruction();
        testDestroyWithQueuedSignalCompletion();
        testConstructWithOneSignal();
        testConstructWithTwoSignals();
        testConstructWithThreeSignals();
        testConstructFromExecutor();
        testConstructFromExecutorWithSignals();
        testMoveConstruct();
        testMoveAssign();
        testMoveAssignCrossContext();

        // Add/remove/clear tests
        testAdd();
        testAddDuplicate();
        testAddInvalidSignal();
        testAddInvalidLargeSignal();
        testRemoveInvalidSignal();
        testRemove();
        testRemoveNotPresent();
        testClear();
        testClearEmpty();

        // Async wait tests
        testWaitWithSignal();
        testWaitWithDifferentSignal();

        // Cancellation tests
        testCancel();
        testCancelBeforeWait();
        testCancelNoWaiters();
        testCancelMultipleTimes();
        testCancelParkedWaitDoesNotCancelNext();
        testWaitWithPreStoppedToken();
        testMidWaitStopCancellation();
        testStopAfterSignalDelivered();
        testWaitAgainAfterStopCancel();
        testNormalDeliveryWithLiveToken();
        testDestroyWithArmedStopToken();
        testConcurrentStopRequestRace();
        testStopFromOtherThreadResumesOnContext();
        testStopRacingTeardown();
        testShutdownWithPendingSignalSet();

        // Multiple signal set tests
        testMultipleSignalSetsOnSameSignal();
        testSignalSetWithMultipleSignals();

        // Queued signal tests
        testQueuedSignal();
        testRemoveOneOfTwoSignals();
        testTwoSetsSameSignalRemoveInBothOrders();
        testSignalDeliveredBeforeWait();
        testTwoServicesDestroyInBothOrders();

        // Registration list surgery

        // Sequential wait tests
        testSequentialWaits();

        // Async-signal-safety / self-pipe regression tests
        testManySequentialSignalCycles();
        testInterleavedQueuedAndWaitedSignals();

        // `results` tests
        testResultsSuccess();
        testResultsCanceled();
        testResultsStructuredBinding();

        // Signal flags tests (cross-platform)
        testFlagsBitwiseOperations();
        testAddWithNoneFlags();
        testAddWithDontCareFlags();

#if BOOST_COROSIO_POSIX
        // Signal flags tests (POSIX only)
        testAddWithFlags();
        testAddWithChildAndResetFlags();
        testAddWithMultipleFlags();
        testAddSameSignalSameFlags();
        testAddSameSignalDifferentFlags();
        testAddSameSignalWithDontCare();
        testAddSameSignalDontCareFirst();
        testMultipleSetsCompatibleFlags();
        testMultipleSetsIncompatibleFlags();
        testMultipleSetsWithDontCare();
        testWaitWithFlagsWorks();
        testDontCareUpgradesToConcreteFlags();
#ifdef SIGRTMAX
        testAddSigrtmax();
#endif
#else
        // Signal flags tests (Windows only)
        testFlagsNotSupportedOnWindows();
        testSignalHandlerNotReinstalledAfterRemove();
#endif

        testShutdownReleasesRegistration();
        testTeardownDoesNotResumeParkedWait();
        testShutdownKeepsOtherContextRegistered();
        testShutdownReleasesWork();
        testSignalOpDestroyReleasesWork();
        testCancelledWaitPostsOutsideMutex();
        testStopCallbackDisarmedAfterCompletion();
    }
};

COROSIO_BACKEND_TESTS(signal_set_test, "boost.corosio.signal_set")

#if BOOST_COROSIO_POSIX && BOOST_COROSIO_HAS_SELECT
namespace {

// Namespace scope: GCC 11 miscompiles a co_await in a static member
// coroutine of a class template.
capy::task<>
count_signals(signal_set& s, std::atomic<int>& n)
{
    for (;;)
    {
        auto [ec, sig] = co_await s.wait();
        std::ignore    = sig;
        if (ec)
            co_return;
        ++n;
    }
}

} // namespace

// Two contexts watch the process's signal pipe. Whichever drains a
// signal delivers it to every context's sets, so a drain running under
// one context's pipe lock posts into the other context's scheduler.
// Neither drain may hold a lock the other context's reactor takes
// first, or the two run threads of a select context and a drain on
// another context deadlock.
template<auto Backend>
struct signal_set_cross_context_test
{
    static constexpr int rounds = 400;

    void run()
    {
        io_context a(Backend);
        io_context b(select);
        signal_set sa(a, SIGINT);
        signal_set sb(b, SIGINT);
        std::atomic<int> na{0}, nb{0};
        // A stop token, unlike cancel(), also ends a wait the counter
        // starts after the request, so run() returns once both finish.
        std::stop_source quit;
        capy::run_async(
            a.get_executor(), quit.get_token())(count_signals(sa, na));
        capy::run_async(
            b.get_executor(), quit.get_token())(count_signals(sb, nb));

        std::thread ra([&] { a.run(); });
        std::thread rb1([&] { b.run(); });
        std::thread rb2([&] { b.run(); });

        // Turns a deadlock into a failure rather than a hung test.
        std::atomic<bool> finished{false};
        std::thread watchdog([&] {
            for (int i = 0; i < 300 && !finished.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!finished.load())
            {
                std::fputs(
                    "signal_set_cross_context: deadlocked\n", stderr);
                std::abort();
            }
        });

        for (int i = 0; i < rounds; ++i)
        {
            std::raise(SIGINT);
            // Lets each round's deliveries race the next drain.
            while (na.load() <= i / 2 && nb.load() <= i / 2)
                std::this_thread::yield();
        }
        while (na.load() < rounds / 2 || nb.load() < rounds / 2)
            std::this_thread::yield();

        quit.request_stop();
        ra.join();
        rb1.join();
        rb2.join();
        finished = true;
        watchdog.join();
        BOOST_TEST_GE(na.load(), rounds / 2);
        BOOST_TEST_GE(nb.load(), rounds / 2);
    }
};

COROSIO_NON_IOCP_BACKEND_TESTS(
    signal_set_cross_context_test, "boost.corosio.signal_set.cross_context")
#endif

} // namespace boost::corosio
