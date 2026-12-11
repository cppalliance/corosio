//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "fault.hpp"
#include "fault_test_utils.hpp"
#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "test_utils.hpp"

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_server.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/thread_pool.hpp>
#include <boost/capy/task.hpp>

#include <cerrno>
#include <chrono>
#include <atomic>
#include <csignal>
#include <stop_token>
#include <system_error>
#include <thread>
#include <memory>
#include <tuple>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#if BOOST_COROSIO_HAS_EPOLL

namespace boost::corosio::test::fault {

namespace {

endpoint
loopback()
{
    return endpoint(ipv4_address::loopback(), 0);
}

} // namespace

struct epoll_faults
{
    void testConstructorFails()
    {
        auto expect_throw = [](sys s, unsigned nth, int err, std::errc code) {
            fault_scope f(s, err, nth);
            expect_system_error([&] { io_context ioc(epoll); }, code);
            BOOST_TEST(f.fired());
        };
        expect_throw(
            sys::epoll_create1, 1, EMFILE, std::errc::too_many_files_open);
        expect_throw(sys::eventfd, 1, EMFILE, std::errc::too_many_files_open);
        expect_throw(sys::epoll_ctl, 1, ENOMEM, std::errc::not_enough_memory);
    }

    // A timerfd the first timer cannot get leaves timers to the
    // epoll_wait timeout instead. The first timer is often made inside
    // a delay's await_suspend, where a throw could only terminate.
    void testFirstTimerWithoutTimerfd()
    {
        auto delay_completes = [](sys which, int err) {
            in_child([=] {
                // Timers that nothing drives would leave run() waiting.
                ::alarm(10);
                io_context ioc(epoll);
                int const before = open_fds();
                bool done        = false;
                auto body        = [&]() -> capy::task<> {
                    auto [ec] =
                        co_await corosio::delay(std::chrono::milliseconds(1));
                    done = !ec;
                };
                fault_scope f(which, err);
                capy::run_async(ioc.get_executor())(body());
                ioc.run();
                return f.fired() && done && open_fds() == before;
            });
        };
        delay_completes(sys::timerfd_create, EMFILE);
        // The timerfd exists when registration fails; it is closed, not
        // left open and unwatched.
        delay_completes(sys::epoll_ctl, ENOMEM);
    }

    void testOpenFails()
    {
        io_context ioc(epoll);
        {
            tcp_socket s(ioc);
            fault_scope f(sys::socket, EMFILE);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::too_many_files_open);
            BOOST_TEST(!s.is_open());
        }
        {
            // The socket already exists when registration fails, so the
            // failure path owns closing it.
            int before = open_fds();
            tcp_socket s(ioc);
            fault_scope f(sys::epoll_ctl, ENOMEM);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::not_enough_memory);
            BOOST_TEST(!s.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
    }

    void testAcceptorRegisterFails()
    {
        io_context ioc(epoll);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(loopback()));
        // listen is where an acceptor first reaches register_descriptor.
        fault_scope f(sys::epoll_ctl, ENOMEM);
        BOOST_TEST(acc.listen() == std::errc::not_enough_memory);
        BOOST_TEST(f.fired());
        // Not latched: the descriptor is still unregistered, so a
        // second listen registers it.
        BOOST_TEST(!acc.listen());
    }

    void testAcceptFails()
    {
        io_context ioc(epoll);
        tcp_acceptor acc(ioc, loopback());
        tcp_socket client(ioc), server(ioc);
        std::error_code aec, aec2;
        auto body = [&]() -> capy::task<> {
            {
                auto [ec] = co_await client.connect(acc.local_endpoint());
                BOOST_TEST(!ec);
            }
            {
                // EINTR is retried inside accept_policy, then the real
                // accept4 succeeds.
                fault_scope f(sys::accept4, EINTR);
                auto [ec] = co_await acc.accept(server);
                BOOST_TEST(f.fired());
                BOOST_TEST(!ec);
            }
            server.close();
            client.close();
            tcp_socket client2(ioc);
            {
                auto [ec] = co_await client2.connect(acc.local_endpoint());
                BOOST_TEST(!ec);
            }
            {
                fault_scope f(sys::accept4, ECONNABORTED);
                auto [ec] = co_await acc.accept(server);
                aec       = ec;
                BOOST_TEST(f.fired());
            }
            {
                auto [ec] = co_await acc.accept(server);
                BOOST_TEST(!ec);
            }
            server.close();
            client2.close();
            tcp_socket client3(ioc);
            {
                auto [ec] = co_await client3.connect(acc.local_endpoint());
                BOOST_TEST(!ec);
            }
            {
                // The accepted fd fails to register: the impl is
                // destroyed, which closes it, and the error is reported.
                int before = open_fds();
                fault_scope f(sys::epoll_ctl, ENOMEM);
                auto [ec] = co_await acc.accept(server);
                aec2      = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST_EQ(open_fds(), before);
            }
            client3.close();
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(aec == std::errc::connection_aborted);
        BOOST_TEST(aec2 == std::errc::not_enough_memory);
        BOOST_TEST(!server.is_open());
    }

    void testRunLoopFaults()
    {
        {
            io_context ioc(epoll);
            fault_scope f(sys::epoll_wait, EINTR);
            bool done = false;
            auto body = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(1));
                done = true;
            };
            capy::run_async(ioc.get_executor())(body());
            ioc.run();
            BOOST_TEST(f.fired());
            BOOST_TEST(done);
        }
        {
            io_context ioc(epoll);
            fault_scope f(sys::epoll_wait, EBADF);
            auto body = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(1));
            };
            capy::run_async(ioc.get_executor())(body());
            expect_system_error(
                [&] { ioc.run(); }, std::errc::bad_file_descriptor);
            BOOST_TEST(f.fired());
        }
        {
            // The failed update must not lose the timer: the next run
            // retries it instead of waiting with the timerfd unarmed.
            io_context ioc(epoll);
            bool done = false;
            auto body = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(1));
                done = true;
            };
            capy::run_async(ioc.get_executor())(body());
            {
                fault_scope f(sys::timerfd_settime, EINVAL);
                expect_system_error(
                    [&] { ioc.run(); }, std::errc::invalid_argument);
                BOOST_TEST(f.fired());
            }
            ioc.restart();
            // The duration only bounds a hang.
            std::ignore = ioc.run_for(std::chrono::seconds(5));
            BOOST_TEST(done);
        }
    }

    // Events the wait collected stay queued when the timer update
    // after it fails, so their operations still complete.
    void testTimerUpdateFailureKeepsEvents()
    {
        io_context ioc(epoll);
        auto [a, b]    = test::must(test::make_socket_pair(ioc));
        bool read_done = false;
        auto reader    = [&]() -> capy::task<> {
            char buf[1];
            auto [ec, n] = co_await b.read_some(capy::mutable_buffer(buf, 1));
            read_done    = !ec;
        };
        // Long enough that the first poll can't find it due already.
        auto holder = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
        };
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(holder());
        std::ignore = ioc.poll();

        // Both the byte and the timer are due before the faulted pass,
        // which checks timers against the clock since it doesn't block.
        char const c = 'x';
        BOOST_TEST_EQ(::send(static_cast<int>(a.native_handle()), &c, 1, 0), 1);
        pollfd pfd{static_cast<int>(b.native_handle()), POLLIN, 0};
        BOOST_TEST_EQ(::poll(&pfd, 1, -1), 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        {
            fault_scope f(sys::timerfd_settime, EINVAL);
            expect_system_error(
                [&] { ioc.poll(); }, std::errc::invalid_argument);
            BOOST_TEST(f.fired());
        }

        ioc.restart();
        // The duration only bounds a hang.
        std::ignore = ioc.run_for(std::chrono::seconds(5));
        BOOST_TEST(read_done);
        if (!read_done)
        {
            b.close();
            ioc.restart();
            ioc.run();
        }
    }

    /* A wake that never left has to be retried, not swallowed.

       `eventfd_armed_` is set before the write, so it stands for a byte
       in the eventfd. A write that failed put none there: leaving the
       flag set would coalesce every later interrupt into a wake that
       does not exist, and a wait only an interrupt could end would
       never end. The second arm is the observable — it can only fire if
       the second interrupt actually reached `write`.
    */
    void testInterruptWriteFails()
    {
        io_context ioc(epoll);
        {
            // stop() is the one interrupt that reaches the eventfd
            // without a reactor thread (reactor_scheduler::stop), and
            // it interrupts only on the transition, so each stop below
            // is one write.
            fault_scope first(sys::write, EIO, 1);
            fault_scope second(sys::write, EIO, 2);
            ioc.stop();
            BOOST_TEST(first.fired());
            BOOST_TEST(!second.fired());
            ioc.restart();
            ioc.stop();
            BOOST_TEST(second.fired());
        }
        // And the loop the failed wakes were aimed at still runs: timed
        // work fires and a stop from inside ends run().
        ioc.restart();
        bool done = false;
        auto body = [&]() -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(1));
            done        = true;
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(done);
    }

    /* Adoption is the acceptor's other way into the reactor.

       `listen()` registers a descriptor the library made; `assign()`
       registers one the caller made, and only that path leaves the
       caller still owning it when the reactor refuses. The acceptor
       has to come back closed with the descriptor untouched.
    */
    void testAcceptorAssignRegisterFails()
    {
        io_context ioc(epoll);
        auto h = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(static_cast<int>(h) >= 0);
        make_native_adoptable(h);
        sockaddr_in sa{};
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        BOOST_TEST_EQ(
            ::bind(
                static_cast<int>(h), reinterpret_cast<sockaddr*>(&sa),
                sizeof(sa)),
            0);
        BOOST_TEST_EQ(::listen(static_cast<int>(h), 1), 0);

        int const before = open_fds();
        tcp_acceptor acc(ioc);
        {
            fault_scope f(sys::epoll_ctl, ENOMEM);
            auto ec = acc.assign(h);
            BOOST_TEST(f.fired());
            BOOST_TEST_EQ(f.count(), 1u);
            BOOST_TEST(ec == std::errc::not_enough_memory);
        }
        BOOST_TEST(!acc.is_open());
        BOOST_TEST(native_socket_valid(h));
        BOOST_TEST_EQ(open_fds(), before);
        // Not latched: the descriptor is still unregistered.
        BOOST_TEST(!acc.assign(h));
        acc.close();
    }

    /* The accept that the reactor dispatches, rather than the one the
       initiator speculates on.

       A first accept4 with no peer waiting reports EAGAIN and parks the
       op, so the second call is the reactor's retry — a different code
       path with its own error and completion arms, and the one an
       accepted descriptor is registered from.
    */
    void testPostedAcceptFails()
    {
        io_context ioc(epoll);
        tcp_acceptor acc(ioc, loopback());
        tcp_socket client(ioc), server(ioc);
        // Opened before any arm so its own registration is not counted.
        BOOST_TEST(!client.open(family::v4));
        std::error_code aec;
        std::stop_source guard;
        auto accept_body = [&]() -> capy::task<> {
            {
                // 1 is the speculative accept, which finds nothing.
                fault_scope f(sys::accept4, EMFILE, 2);
                auto [ec] = co_await acc.accept(server);
                aec       = ec;
                BOOST_TEST(f.fired());
            }
            // A refused accept dequeues nothing, so the acceptor is
            // still open and the connection still pending.
            auto [ec] = co_await acc.accept(server);
            BOOST_TEST(!ec);
            guard.request_stop();
        };
        auto connect_body = [&]() -> capy::task<> {
            auto [ec] = co_await client.connect(acc.local_endpoint());
            BOOST_TEST(!ec);
        };
        // The second accept only resolves if the refused one left the
        // pending connection alone; a run loop that never returns
        // would otherwise read as a job timeout rather than a failure.
        bool expired = false;
        capy::run_async(ioc.get_executor())(accept_body());
        capy::run_async(ioc.get_executor())(connect_body());
        capy::run_async(
            ioc.get_executor(), guard.get_token())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(aec == std::errc::too_many_files_open);
        BOOST_TEST(server.is_open());
    }

    /* A server whose executor belongs to another context pauses on
       its own io_context when accept runs out of descriptors; taking
       the timer from the executor's context would terminate.
    */
    void testServerBackoffOnForeignExecutor()
    {
        io_context ioc(epoll);
        capy::thread_pool pool(1);
        std::atomic<int> served{0};

        class closing_worker : public tcp_server::worker_base
        {
            io_context& ctx_;
            tcp_socket sock_;
            std::atomic<int>& served_;

        public:
            closing_worker(io_context& ctx, std::atomic<int>& served)
                : ctx_(ctx)
                , sock_(ctx)
                , served_(served)
            {
            }

            tcp_socket& socket() override
            {
                return sock_;
            }

            void run(tcp_server::launcher launch) override
            {
                launch(ctx_.get_executor(), [](tcp_socket* s) -> capy::task<> {
                    s->close();
                    co_return;
                }(&sock_));
                // Counted only once the session holds work on ctx_, so
                // the driver's stop cannot let ioc.run() return first.
                served_.fetch_add(1);
            }
        };

        class server : public tcp_server
        {
        public:
            server(
                io_context& ctx, capy::thread_pool& p, std::atomic<int>& served)
                : tcp_server(ctx, p.get_executor())
            {
                std::vector<std::unique_ptr<worker_base>> v;
                v.push_back(std::make_unique<closing_worker>(ctx, served));
                set_workers(std::move(v));
            }
        };

        server srv(ioc, pool, served);
        BOOST_TEST(!srv.bind(loopback()));
        auto const port = srv.local_endpoint().port();
        fault_scope f(sys::accept4, EMFILE, 1, any_thread);
        srv.start();

        auto driver = [&]() -> capy::task<> {
            tcp_socket c(ioc);
            auto [cec] =
                co_await c.connect(endpoint(ipv4_address::loopback(), port));
            BOOST_TEST(!cec);
            // Bounds a hang, not a timing assertion.
            for (int i = 0; i < 300 && served.load() == 0; ++i)
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(10));
            srv.stop();
        };
        capy::run_async(ioc.get_executor())(driver());
        ioc.run();
        srv.join();
        pool.join();
        BOOST_TEST(f.fired());
        BOOST_TEST_EQ(served.load(), 1);
    }

    void testPostedAcceptRegisterFails()
    {
        io_context ioc(epoll);
        tcp_acceptor acc(ioc, loopback());
        tcp_socket client(ioc), server(ioc);
        BOOST_TEST(!client.open(family::v4));
        std::error_code aec;
        int leaked       = 0;
        auto accept_body = [&]() -> capy::task<> {
            int const before = open_fds();
            fault_scope f(sys::epoll_ctl, ENOMEM);
            auto [ec] = co_await acc.accept(server);
            aec       = ec;
            BOOST_TEST(f.fired());
            BOOST_TEST_EQ(f.count(), 1u);
            // The peer implementation owns the accepted descriptor by
            // then, so destroying it is what closes it.
            leaked = open_fds() - before;
        };
        auto connect_body = [&]() -> capy::task<> {
            auto [ec] = co_await client.connect(acc.local_endpoint());
            BOOST_TEST(!ec);
        };
        capy::run_async(ioc.get_executor())(accept_body());
        capy::run_async(ioc.get_executor())(connect_body());
        ioc.run();
        BOOST_TEST(aec == std::errc::not_enough_memory);
        BOOST_TEST(!server.is_open());
        BOOST_TEST_EQ(leaked, 0);
    }

    // Arming timers from a handler on the loop while no thread is
    // blocked in epoll_wait marks timerfd_stale_ without writing to the
    // wakeup eventfd.
    void testOnLoopTimerSkipsEventfdWrite()
    {
        io_context ioc(epoll);
        std::size_t writes = 1;
        bool done          = false;
        fault_scope f(sys::write, EIO, 1u << 30);
        auto body = [&]() -> capy::task<> {
            auto [ec] = co_await corosio::delay(std::chrono::milliseconds(1));
            writes    = f.count();
            done      = !ec;
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST_EQ(writes, 0u);
        BOOST_TEST(done);
    }

    void run()
    {
        if (skip_under_valgrind())
            return;
        testConstructorFails();
        testFirstTimerWithoutTimerfd();
        testOpenFails();
        testAcceptorRegisterFails();
        testAcceptFails();
        testRunLoopFaults();
        testTimerUpdateFailureKeepsEvents();
        testInterruptWriteFails();
        testAcceptorAssignRegisterFails();
        testPostedAcceptFails();
        testServerBackoffOnForeignExecutor();
        testPostedAcceptRegisterFails();
        testOnLoopTimerSkipsEventfdWrite();
    }
};

TEST_SUITE(epoll_faults, "boost.corosio.fault.epoll");

} // namespace boost::corosio::test::fault

#endif
