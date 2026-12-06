//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "must.hpp"
#include "test_suite.hpp"

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/backend.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <system_error>
#include <thread>
#include <utility>

#include <sys/socket.h>

namespace boost::corosio {

namespace {

capy::task<>
read_one_byte(
    tcp_socket& sock,
    std::atomic<bool>& completed,
    std::error_code& out_ec)
{
    char buf[1]{};
    auto [ec, n] = co_await sock.read_some(capy::mutable_buffer(buf, 1));
    (void)n;
    out_ec = ec;
    completed.store(true, std::memory_order_release);
}

capy::task<>
wait_for_signal(
    signal_set& sigs,
    std::atomic<bool>& completed,
    std::error_code& out_ec)
{
    auto [ec, signum] = co_await sigs.wait();
    (void)signum;
    out_ec = ec;
    completed.store(true, std::memory_order_release);
}

capy::task<>
accept_one(
    tcp_acceptor& acc,
    tcp_socket& peer,
    std::atomic<bool>& completed,
    std::error_code& out_ec)
{
    auto [ec] = co_await acc.accept(peer);
    out_ec    = ec;
    completed.store(true, std::memory_order_release);
}

} // namespace

struct uring_do_one_accounting_test
{
    // Starting an async operation queues submit_sqes_op to flush the SQE
    // batch. poll_one() and poll() must return 0 when no user handler runs,
    // and run_one() / run_one_for() must not return 1 before the user
    // coroutine actually resumes.
    void testSubmitSqesOpNotCounted()
    {
        native_io_context<uring> ioc;
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));
        ioc.restart();

        std::atomic<bool> completed{false};
        std::error_code read_ec;

        capy::run_async(ioc.get_executor())(
            read_one_byte(s1, completed, read_ec));

        // run_async posts the initial coroutine resume, so 1 user handler
        // runs to reach co_await read_some(), which submits the read SQE
        // and posts submit_sqes_op. poll() must return 1 (not 2).
        std::size_t n = ioc.poll();
        BOOST_TEST_EQ(n, 1u);
        BOOST_TEST(!completed.load(std::memory_order_acquire));

        // Now only the blocked read is pending; no user handler is ready.
        BOOST_TEST_EQ(ioc.poll_one(), 0u);
        BOOST_TEST(!completed.load(std::memory_order_acquire));

        // run_one_for() with no peer data must time out and return 0.
        BOOST_TEST_EQ(
            ioc.run_one_for(std::chrono::milliseconds(15)), 0u);
        BOOST_TEST(!completed.load(std::memory_order_acquire));

        // Unblock the read from another thread after a short delay and
        // verify run_one() waits for and resumes the user coroutine.
        std::thread writer([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            char b      = 'x';
            std::ignore = ::send(s2.native_handle(), &b, 1, 0);
        });

        BOOST_TEST_EQ(ioc.run_one(), 1u);
        BOOST_TEST(completed.load(std::memory_order_acquire));
        BOOST_TEST(!read_ec);

        writer.join();
        s1.close();
        s2.close();
    }

    // When submit_op_ is queued at the start of run_one_for(), do_one must
    // flush submit_op_ internally and still wait up to the timeout for the
    // peer rather than returning 1 immediately for submit_op_.
    void testRunOneForWithQueuedSubmitOp()
    {
        native_io_context<uring> ioc;
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));
        ioc.restart();

        std::atomic<bool> completed{false};
        std::error_code read_ec;

        capy::run_async(ioc.get_executor())(
            read_one_byte(s1, completed, read_ec));
        BOOST_TEST_EQ(ioc.run_one(), 1u);
        BOOST_TEST(!completed.load(std::memory_order_acquire));

        // Now submit_op_ is queued in completed_ops_. run_one_for() must
        // flush submit_op_ internally and wait for the peer's byte.
        std::thread writer([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            char b      = 'y';
            std::ignore = ::send(s2.native_handle(), &b, 1, 0);
        });

        BOOST_TEST_EQ(
            ioc.run_one_for(std::chrono::milliseconds(500)), 1u);
        BOOST_TEST(completed.load(std::memory_order_acquire));
        BOOST_TEST(!read_ec);

        writer.join();
        s1.close();
        s2.close();
    }

    // signal_drain_op_ drains the signal self-pipe and delivers pending
    // signals; do_one must not count it as a user handler completion.
    void testSignalDrainOpNotCounted()
    {
        native_io_context<uring> ioc;
        signal_set sigs(ioc, SIGUSR1);

        std::atomic<bool> completed{false};
        std::error_code sig_ec;

        capy::run_async(ioc.get_executor())(
            wait_for_signal(sigs, completed, sig_ec));

        // Drive initial coroutine startup so sigs.wait() is armed.
        BOOST_TEST_EQ(ioc.poll(), 1u);
        BOOST_TEST(!completed.load(std::memory_order_acquire));

        // Raise SIGUSR1. The ring CQE enqueues signal_drain_op_, which
        // drains the pipe and posts signal_op; signal_op in turn posts the
        // waiting coroutine. Without counting signal_drain_op_, run()
        // executes exactly 2 handlers (signal_op + coroutine resume), not 3.
        BOOST_TEST_EQ(::raise(SIGUSR1), 0);

        BOOST_TEST_EQ(ioc.run(), 2u);
        BOOST_TEST(completed.load(std::memory_order_acquire));
        BOOST_TEST(!sig_ec);
    }

    // uring_multi_accept_op's terminal CQE queues an internal arming-end
    // cleanup op; do_one must not count it as a user handler completion.
    void testMultiAcceptEndOpNotCounted()
    {
        native_io_context<uring> ioc;
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));
        ioc.restart();

        // Keep outstanding_work_ > 0 so poll() continues entering do_one
        // after the acceptor is closed.
        std::atomic<bool> read_done{false};
        std::error_code read_ec;
        capy::run_async(ioc.get_executor())(
            read_one_byte(s1, read_done, read_ec));

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        tcp_socket peer(ioc);

        std::atomic<bool> accept_done{false};
        std::error_code accept_ec;
        capy::run_async(ioc.get_executor())(
            accept_one(acc, peer, accept_done, accept_ec));

        // Start both coroutines (2 initial resumes) and flush their SQEs.
        BOOST_TEST_EQ(ioc.poll(), 2u);
        BOOST_TEST(!read_done.load(std::memory_order_acquire));
        BOOST_TEST(!accept_done.load(std::memory_order_acquire));

        // Close the acceptor: this cancels the accept waiter (1 user handler)
        // AND cancels the multishot accept arming (producing a terminal CQE
        // that queues uring_multi_accept_op).
        acc.close();

        // Drain completions until the accept coroutine completes. Exactly 1
        // user handler (accept_one's cancellation) should be counted, not 2.
        std::size_t count = 0;
        for (int i = 0; i < 20; ++i)
        {
            count += ioc.poll();
            if (accept_done.load(std::memory_order_acquire))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Pump a few more polls to ensure any trailing terminal CQE for the
        // multishot arming is reaped and processed without inflating count.
        for (int i = 0; i < 5; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            count += ioc.poll();
        }

        BOOST_TEST(accept_done.load(std::memory_order_acquire));
        BOOST_TEST_EQ(count, 1u);

        s1.close();
        s2.close();
        ioc.run();
    }

    void run()
    {
        testSubmitSqesOpNotCounted();
        testRunOneForWithQueuedSubmitOp();
        testSignalDrainOpNotCounted();
        testMultiAcceptEndOpNotCounted();
    }
};

TEST_SUITE(
    uring_do_one_accounting_test,
    "boost.corosio.native.uring.do_one_accounting");

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_URING
