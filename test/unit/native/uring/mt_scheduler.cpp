//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// io_uring scheduler paths that need contended, multi-threaded dispatch: a
// follower parked in cond_.wait_for while another thread holds the ring
// leadership, woken by work posted from a foreign thread. Durations only
// bound blocking; nothing asserts elapsed time.

#include "must.hpp"
#include "test_suite.hpp"

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/delay.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/native/detail/uring/uring_socket_ops.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>

#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <stop_token>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace boost::corosio {

// A poll on a pipe that never becomes readable, so only a cancel can
// complete it.
struct cancel_probe_op : detail::uring_op
{
    int fd = -1;
    std::atomic<bool> done{false};
    int result = 0;

    cancel_probe_op() noexcept : uring_op(&on_done, &on_cqe) {}

    static void do_prep(detail::uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        ::io_uring_prep_poll_add(
            sqe, static_cast<cancel_probe_op*>(base)->fd, POLLIN);
    }

    static void on_cqe(
        detail::uring_op* base,
        int res,
        unsigned /*flags*/,
        capy::work_queue& local) noexcept
    {
        base->res = res;
        local.push(base);
    }

    static void on_done(
        void* /*owner*/,
        detail::scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self   = static_cast<cancel_probe_op*>(base);
        self->result = self->res;
        self->done   = true;
    }
};

struct uring_probe_context : native_io_context<uring>
{
    using native_io_context<uring>::native_io_context;

    detail::uring_scheduler& scheduler() noexcept
    {
        return *static_cast<detail::uring_scheduler*>(sched_);
    }
};

struct uring_mt_scheduler_test
{
    void testForeignPostWakesParkedFollower()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        // A parked read keeps outstanding work alive so both runner threads
        // stay inside the scheduler: one leads the ring, the other parks in
        // cond_.wait_for. Each foreign post then has a follower to wake.
        // The closure is a named local (not a temporary), so the suspended
        // coroutine's captures outlive it.
        char buf[4];
        bool resumed = false;
        auto reader  = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = ec;
            std::ignore = n;
            resumed     = true;
        };
        capy::run_async(ex)(reader());

        std::atomic<int> entered{0};
        std::atomic<int> nops{0};
        // A fixed slice count (rather than a work-gated one) keeps both
        // threads in the scheduler through quiet windows: with the read
        // parked, one thread leads the ring while the other parks in
        // cond_.wait_for and times out, then they trade roles.
        auto slice = [&] {
            entered.fetch_add(1);
            for (int i = 0; i < 8; ++i)
                std::ignore = ioc.run_one_for(std::chrono::milliseconds(5));
        };
        std::thread ra(slice), rb(slice);

        while (entered.load() < 2)
        {
        }
        for (int i = 0; i < 20; ++i)
        {
            // The counter travels as a parameter: a loop-scoped closure
            // would die before the runner threads execute the frame that
            // references it.
            capy::run_async(ex)([](std::atomic<int>* n) -> capy::task<> {
                n->fetch_add(1);
                co_return;
            }(&nops));
        }
        ra.join();
        rb.join();

        // Drain any posts the fixed slices did not reach, plus the read.
        s1.cancel();
        ioc.restart();
        ioc.run();
        BOOST_TEST_EQ(nops.load(), 20);
        BOOST_TEST(resumed);
    }

    // unsafe_io keeps the scheduler lock, so a foreign thread may post;
    // the run thread blocked in the kernel must wake for it rather than
    // sleep until the pending hour-long timer expires.
    void testForeignPostWakesUnsafeIoRun()
    {
        io_context_options opts;
        opts.locking = locking_mode::unsafe_io;
        native_io_context<uring> ioc(opts, 1);
        auto ex = ioc.get_executor();

        std::stop_source keep;
        capy::run_async(ex, keep.get_token())([]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::hours(1));
        }());

        std::atomic<bool> finished{false};
        std::thread watchdog([&] {
            for (int i = 0; i < 300 && !finished.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!finished.load())
            {
                std::fputs("unsafe_io: foreign post never woke run()\n", stderr);
                std::abort();
            }
        });
        std::thread poster([&] {
            // Lets run() block in the kernel first; a post that lands
            // earlier only lets the test pass without exercising the wake.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            capy::run_async(ex)([](std::stop_source& k) -> capy::task<> {
                k.request_stop();
                co_return;
            }(keep));
        });

        ioc.run();
        finished = true;
        poster.join();
        watchdog.join();
    }

    // With a kernel thread polling the submission queue, submitting a
    // cancel only hands it over. Closing the descriptor before that
    // thread resolves the number would leave the read armed for good.
    void testSqpollCloseCancelsParkedRead()
    {
        io_context_options opts;
        opts.enable_sqpoll     = true;
        opts.sq_thread_idle_ms = 1000;
        native_io_context<uring> ioc(opts, 1);
        int stranded = 0;
        for (int i = 0; i < 50; ++i)
        {
            int sv[2];
            BOOST_TEST(
                ::socketpair(
                    AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                    sv) == 0);
            local_stream_socket s(ioc);
            BOOST_TEST(!s.assign(sv[0]));
            bool done = false;
            std::error_code rec;
            char buf[8];
            capy::run_async(ioc.get_executor())(
                [](local_stream_socket& s, char* b, bool& done,
                   std::error_code& ec) -> capy::task<> {
                    auto [e, n] =
                        co_await s.read_some(capy::mutable_buffer(b, 8));
                    std::ignore = n;
                    ec          = e;
                    done        = true;
                }(s, buf, done, rec));
            ioc.restart();
            std::ignore = ioc.poll();
            // Lets the kernel thread take the read, so it is armed.
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            s.close();
            ioc.restart();
            // Bounded only to fail rather than hang.
            for (int k = 0; k < 50 && !done; ++k)
                std::ignore = ioc.run_one_for(std::chrono::milliseconds(20));
            if (!done || rec != capy::cond::canceled)
                ++stranded;
            ::close(sv[1]);
            ioc.restart();
            while (!done && ioc.run_one_for(std::chrono::seconds(1)) != 0)
            {
            }
        }
        BOOST_TEST_EQ(stranded, 0);
    }

    // A stop that lands after an initiator found the op uncancelled,
    // but before its SQE is linked, finds nothing to cancel yet; the
    // link must cancel the op itself.
    void testStopBeforeLinkCancelsOp()
    {
        uring_probe_context ctx;
        auto& sched = ctx.scheduler();
        int p[2];
        BOOST_TEST_EQ(::pipe2(p, O_NONBLOCK | O_CLOEXEC), 0);

        cancel_probe_op op;
        op.fd     = p[0];
        op.sched_ = &sched;
        std::stop_source src;
        op.start(src.get_token());
        sched.work_started();

        src.request_stop();
        detail::uring_submit_op(sched, &op);

        // Bounds a hang, not a timing assertion.
        while (!op.done && ctx.run_one_for(std::chrono::seconds(5)) != 0)
        {
        }
        BOOST_TEST(op.done);
        BOOST_TEST_EQ(op.result, -ECANCELED);

        if (!op.done)
        {
            std::ignore = ::write(p[1], "x", 1);
            ctx.restart();
            ctx.run();
        }
        ::close(p[0]);
        ::close(p[1]);
    }

    // A ring that defers completion work to its submitting thread is
    // only usable when that work still reaches a thread asleep outside
    // the ring.
    void testRingDefersCompletionWorkWhenSupported()
    {
        ::io_uring probe{};
        io_uring_params p{};
        unsigned const taskrun =
            IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
        p.flags              = IORING_SETUP_SUBMIT_ALL | taskrun;
        bool const supported = ::io_uring_queue_init_params(8, &probe, &p) == 0;
        if (supported)
            ::io_uring_queue_exit(&probe);

        uring_probe_context plain;
        BOOST_TEST_EQ(
            plain.scheduler().ring()->flags & taskrun,
            supported ? taskrun : 0u);

        // The SQPOLL ring refuses the flags; it must keep SUBMIT_ALL.
        io_context_options opts;
        opts.enable_sqpoll = true;
        uring_probe_context polled(opts, 1);
        auto const flags = polled.scheduler().ring()->flags;
        BOOST_TEST_EQ(flags & taskrun, 0u);
        if (supported)
            BOOST_TEST_NE(flags & IORING_SETUP_SUBMIT_ALL, 0u);
    }

    // This thread submits the read, then sleeps in a join while another
    // thread leads the ring. The kernel finishes the read on the
    // submitting thread, so the leader sees it only if that thread is
    // woken to do so.
    void testSleepingSubmitterStillCompletes()
    {
        uring_probe_context ioc;
        int sv[2];
        BOOST_TEST(
            ::socketpair(
                AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) ==
            0);
        local_stream_socket s(ioc);
        BOOST_TEST(!s.assign(sv[0]));

        char buf     = 0;
        bool resumed = false;
        capy::run_async(ioc.get_executor())(
            [](local_stream_socket& s, char* b, bool& resumed) -> capy::task<> {
                auto [ec, n] = co_await s.read_some(capy::mutable_buffer(b, 1));
                std::ignore  = ec;
                std::ignore  = n;
                resumed      = true;
            }(s, &buf, resumed));
        std::ignore = ioc.poll();
        BOOST_TEST(!resumed);
        BOOST_TEST_EQ(::io_uring_sq_ready(ioc.scheduler().ring()), 0u);

        std::atomic<bool> finished{false};
        std::thread watchdog([&] {
            for (int i = 0; i < 300 && !finished.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (!finished.load())
            {
                std::fputs(
                    "sleeping submitter: read never completed\n", stderr);
                std::abort();
            }
        });
        std::thread leader([&] { ioc.run(); });
        std::thread writer([&] {
            // Lets this thread fall asleep in the join first; an earlier
            // write only lets the test pass without exercising the wake.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::ignore = ::write(sv[1], "x", 1);
        });
        writer.join();
        leader.join();
        finished = true;
        watchdog.join();

        BOOST_TEST(resumed);
        BOOST_TEST_EQ(buf, 'x');
        ::close(sv[1]);
    }

    // Completion work owed to this thread waits for its next kernel
    // entry. A pass that only peeks must still finish it while handlers
    // keep the thread in user space.
    void testPeekingPassFindsWaitingCompletion()
    {
        uring_probe_context ioc;
        int sv[2];
        BOOST_TEST(
            ::socketpair(
                AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) ==
            0);
        local_stream_socket s(ioc);
        BOOST_TEST(!s.assign(sv[0]));

        char buf     = 0;
        bool resumed = false;
        capy::run_async(ioc.get_executor())(
            [](local_stream_socket& s, char* b, bool& resumed) -> capy::task<> {
                auto [ec, n] = co_await s.read_some(capy::mutable_buffer(b, 1));
                std::ignore  = ec;
                std::ignore  = n;
                resumed      = true;
            }(s, &buf, resumed));
        std::ignore = ioc.poll();
        BOOST_TEST(!resumed);
        BOOST_TEST_EQ(::io_uring_sq_ready(ioc.scheduler().ring()), 0u);

        std::atomic<bool> written{false};
        std::thread writer([&] {
            std::ignore = ::write(sv[1], "x", 1);
            written.store(true);
        });
        // Spins rather than blocks: any kernel entry here would finish
        // the work before the pass gets to.
        while (!written.load())
        {
        }
        std::ignore = ioc.poll();
        BOOST_TEST(resumed);
        BOOST_TEST_EQ(buf, 'x');

        writer.join();
        if (!resumed)
        {
            ioc.restart();
            ioc.run();
        }
        ::close(sv[1]);
    }

    // With a long timer pending and active I/O across multiple runner
    // threads, ioc.stop() must wake the leader promptly instead of
    // blocking until the timer expires.
    void testStopReturnsPromptlyWithLongTimerAndActiveOps()
    {
        for (int iter = 0; iter < 5; ++iter)
        {
            native_io_context<uring> ioc;
            auto ex = ioc.get_executor();
            auto [s1, s2] = test::must(
                test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

            std::stop_source timer_stop;
            capy::run_async(ex, timer_stop.get_token())([]() -> capy::task<> {
                std::ignore = co_await delay(std::chrono::seconds(60));
            }());

            std::atomic<bool> stop_io{false};
            capy::run_async(ex)(
                [](tcp_socket& a, tcp_socket& b,
                   std::atomic<bool>& done) -> capy::task<> {
                    char wbuf[8] = "ping!!!";
                    char rbuf[8]{};
                    while (!done.load(std::memory_order_relaxed))
                    {
                        auto [wec, wn] = co_await a.write_some(
                            capy::const_buffer(wbuf, sizeof(wbuf)));
                        if (wec || wn == 0)
                            co_return;
                        auto [rec, rn] = co_await b.read_some(
                            capy::mutable_buffer(rbuf, sizeof(rbuf)));
                        if (rec || rn == 0)
                            co_return;
                    }
                }(s1, s2, stop_io));

            std::vector<std::thread> runners;
            runners.reserve(4);
            for (int i = 0; i < 4; ++i)
                runners.emplace_back([&] { ioc.run(); });

            std::this_thread::sleep_for(std::chrono::milliseconds(30));

            auto const t0 = std::chrono::steady_clock::now();
            ioc.stop();
            for (auto& t : runners)
                t.join();
            auto const elapsed = std::chrono::steady_clock::now() - t0;

            BOOST_TEST(elapsed < std::chrono::seconds(5));

            stop_io.store(true, std::memory_order_relaxed);
            timer_stop.request_stop();
            s1.close();
            s2.close();
        }
    }

    // When a parked accept is the sole outstanding work on a server
    // io_context and a peer connects from outside that context, the CQE
    // handoff must not drop outstanding_work_ to zero and stop run()
    // before the accept coroutine resumes.
    void testSoleParkedAcceptCompletesInRun()
    {
        native_io_context<uring> srv_ioc;
        native_io_context<uring> caller_ioc;
        tcp_acceptor acc(srv_ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        endpoint const ep(ipv4_address::loopback(), acc.local_endpoint().port());

        tcp_socket accepted_peer(srv_ioc);
        std::atomic<bool> accept_resumed{false};
        std::error_code accept_ec;
        // Run the coroutine on caller_ioc so srv_ioc holds no root
        // work_guard — the parked accept is srv_ioc's sole work unit.
        capy::run_async(caller_ioc.get_executor())(
            [](tcp_acceptor& a, tcp_socket& peer,
               std::atomic<bool>& resumed,
               std::error_code& out_ec) -> capy::task<> {
                auto [ec] = co_await a.accept(peer);
                out_ec    = ec;
                resumed.store(true, std::memory_order_release);
            }(acc, accepted_peer, accept_resumed, accept_ec));

        std::ignore = caller_ioc.poll();
        std::ignore = srv_ioc.poll();
        BOOST_TEST(!accept_resumed.load(std::memory_order_acquire));

        native_io_context<uring> cli_ioc;
        tcp_socket cli(cli_ioc);
        std::thread client_thread([&] {
            capy::run_async(cli_ioc.get_executor())(
                [](tcp_socket& c, endpoint target) -> capy::task<> {
                    std::ignore = co_await c.connect(target);
                }(cli, ep));
            cli_ioc.run();
        });

        srv_ioc.run();
        client_thread.join();
        std::ignore = caller_ioc.poll();

        bool const ok = accept_resumed.load(std::memory_order_acquire);
        BOOST_TEST(ok);
        BOOST_TEST(!accept_ec);
        if (!ok)
        {
            acc.close();
            srv_ioc.restart();
            srv_ioc.run();
            caller_ioc.restart();
            caller_ioc.run();
        }
        accepted_peer.close();
        cli.close();
        acc.close();
    }

    // Attaching the first timer service while a runner is already blocked
    // in run() must wake the ring pass and re-read timers() so the newly
    // attached timer expires promptly.
    void testFirstTimerAttachedWhileBlockedExpiresOnWake()
    {
        native_io_context<uring> ioc;
        int sv[2];
        BOOST_TEST_EQ(
            ::socketpair(
                AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv),
            0);
        local_stream_socket sock(ioc);
        BOOST_TEST(!sock.assign(sv[0]));

        std::stop_source read_stop;
        char rbuf = 0;
        capy::run_async(ioc.get_executor(), read_stop.get_token())(
            [](local_stream_socket& s, char* b) -> capy::task<> {
                std::ignore =
                    co_await s.read_some(capy::mutable_buffer(b, 1));
            }(sock, &rbuf));
        // Submit the read SQE before any timer_service exists on ioc.
        std::ignore = ioc.poll();

        std::atomic<bool> timer_fired{false};
        native_io_context<uring> driver;
        std::thread attacher([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            capy::run_async(driver.get_executor())(
                [](native_io_context<uring>& target,
                   std::stop_source& rstop,
                   std::atomic<bool>& fired) -> capy::task<> {
                    detail::timer t(target);
                    t.expires_after(std::chrono::milliseconds(10));
                    auto [ec] = co_await t.wait();
                    if (!ec)
                        fired.store(true, std::memory_order_release);
                    rstop.request_stop();
                }(ioc, read_stop, timer_fired));
            driver.run();
        });

        ioc.run();
        attacher.join();

        BOOST_TEST(timer_fired.load(std::memory_order_acquire));
        ::close(sv[1]);
    }

    // Direct callers of uring_t::construct(ctx, hint) bypass io_context's
    // finish_construction(), so run/poll entry points must still lazily
    // initialize the ring before touching liburing state.
    void testDirectBackendConstructPostAndRun()
    {
        struct raw_context : capy::execution_context
        {
            raw_context() : capy::execution_context(this) {}
            ~raw_context()
            {
                shutdown();
                destroy();
            }
        };

        struct count_op final : detail::scheduler_op
        {
            int* count = nullptr;
            void operator()() override
            {
                ++(*count);
            }
        };

        raw_context ctx;
        auto& sched = uring_t::construct(ctx, 1);

        int ran = 0;
        count_op op;
        op.count = &ran;

        // Extra work unit forces poll() past the posted handler into
        // run_task(), exercising ::io_uring_sq_ready(&ring_).
        sched.work_started();
        sched.post(&op);
        std::size_t const n = sched.poll();
        BOOST_TEST_EQ(n, 1u);
        BOOST_TEST_EQ(ran, 1);
        sched.work_finished();
    }

    void run()
    {
        testRingDefersCompletionWorkWhenSupported();
        testPeekingPassFindsWaitingCompletion();
        testSleepingSubmitterStillCompletes();
        testStopBeforeLinkCancelsOp();
        testForeignPostWakesParkedFollower();
        testForeignPostWakesUnsafeIoRun();
        testSqpollCloseCancelsParkedRead();
        testStopReturnsPromptlyWithLongTimerAndActiveOps();
        testSoleParkedAcceptCompletesInRun();
        testFirstTimerAttachedWhileBlockedExpiresOnWake();
        testDirectBackendConstructPostAndRun();
    }
};

TEST_SUITE(uring_mt_scheduler_test, "boost.corosio.native.uring.mt_scheduler");

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_URING
