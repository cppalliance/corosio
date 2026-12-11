//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "fault.hpp"
#include "fault_test_utils.hpp"
#include "context.hpp"
#include "test_suite.hpp"
#include "test_utils.hpp"

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/posix_stream_descriptor.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <system_error>
#include <thread>
#include <tuple>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#if BOOST_COROSIO_HAS_KQUEUE

namespace boost::corosio::test::fault {

namespace {

endpoint
loopback()
{
    return endpoint(ipv4_address::loopback(), 0);
}

} // namespace

/* kqueue-specific fault coverage.

   Every registration, interruption and wait on this backend is one
   symbol, kevent(), so an arm's `nth` has to be read against the
   syscall order of the operation under test rather than against a
   symbol that only the run loop uses. The scheduler issues exactly one
   kevent() while constructing (the EVFILT_USER registration), so a
   scope armed after the io_context exists starts counting at the next
   one.
*/
struct kqueue_faults
{
    void testConstructorFails()
    {
        auto expect_throw = [](sys s, unsigned nth, int err, std::errc code) {
            int before = open_fds();
            fault_scope f(s, err, nth);
            expect_system_error([&] { io_context ioc(kqueue); }, code);
            BOOST_TEST(f.fired());
            // Every constructor failure past kqueue() closes the queue
            // before throwing (the kqueue_scheduler constructor).
            BOOST_TEST_EQ(open_fds(), before);
        };
        expect_throw(sys::kqueue, 1, EMFILE, std::errc::too_many_files_open);
        // The only fcntl the scheduler makes is FD_CLOEXEC on the queue.
        expect_throw(sys::fcntl, 1, EINVAL, std::errc::invalid_argument);
        // 1 is the EVFILT_USER registration used to interrupt the wait.
        expect_throw(sys::kevent, 1, ENOMEM, std::errc::not_enough_memory);
    }

    void testOpenFails()
    {
        io_context ioc(kqueue);
        {
            tcp_socket s(ioc);
            fault_scope f(sys::socket, EMFILE);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::too_many_files_open);
            BOOST_TEST(!s.is_open());
        }
        // F_GETFL, F_SETFL(O_NONBLOCK) and F_SETFD(FD_CLOEXEC), in that
        // order (kqueue_traits::set_fd_options).
        for (unsigned nth : {1u, 2u, 3u})
        {
            int before = open_fds();
            tcp_socket s(ioc);
            fault_scope f(sys::fcntl, EINVAL, nth);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::invalid_argument);
            BOOST_TEST(!s.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
        {
            // SO_NOSIGPIPE is the one setsockopt an AF_INET open
            // makes, and it is fatal: this backend's write policy
            // spells its writes writev() (write_policy::write) and
            // write() (write_policy::write_one), neither of which carries
            // per-call SIGPIPE suppression, so the socket-level flag
            // is the only guard.
            int before = open_fds();
            tcp_socket s(ioc);
            fault_scope f(sys::setsockopt, ENOPROTOOPT);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::no_protocol_option);
            BOOST_TEST(!s.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
        {
            // The socket already exists when registration fails, so the
            // failure path owns closing it.
            int before = open_fds();
            tcp_socket s(ioc);
            fault_scope f(sys::kevent, ENOMEM);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::not_enough_memory);
            BOOST_TEST(!s.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
        // An acceptor reaches the same options through a configure
        // function of its own (kqueue_traits::configure_ip_acceptor),
        // which has its own error leg to leave through.
        {
            int before = open_fds();
            tcp_acceptor acc(ioc);
            fault_scope f(sys::fcntl, EINVAL);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::invalid_argument);
            BOOST_TEST(!acc.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
        {
            int before = open_fds();
            tcp_acceptor acc(ioc);
            fault_scope f(sys::setsockopt, ENOPROTOOPT);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            // v4 asks for no address-family option, so SO_NOSIGPIPE is
            // the only setsockopt the open makes.
            BOOST_TEST_EQ(f.count(), 1u);
            BOOST_TEST(ec == std::errc::no_protocol_option);
            BOOST_TEST(!acc.is_open());
            BOOST_TEST_EQ(open_fds(), before);
        }
    }

    void testAssignRegisterFails()
    {
        io_context ioc(kqueue);
        int before = open_fds();
        auto h     = make_native_socket(AF_INET, SOCK_STREAM);
        make_native_adoptable(h);
        {
            // assign rolls its own registration failure back rather
            // than closing anything: fd_ and registered_events return
            // to their closed values and the caller keeps the
            // descriptor it passed in
            // (reactor_basic_socket::init_and_register).
            tcp_socket s(ioc);
            int held = open_fds();
            fault_scope f(sys::kevent, ENOMEM);
            auto ec = s.assign(h);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::not_enough_memory);
            BOOST_TEST(!s.is_open());
            BOOST_TEST_EQ(open_fds(), held);
            BOOST_TEST(native_socket_valid(h));
        }
        close_native_socket(h);
        BOOST_TEST_EQ(open_fds(), before);
    }

    void testAcceptorRegisterFails()
    {
        io_context ioc(kqueue);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(loopback()));
        // An acceptor reaches register_descriptor for the first time at
        // listen (reactor_acceptor::do_listen); open only creates and
        // configures the fd.
        fault_scope f(sys::kevent, ENOMEM);
        BOOST_TEST(acc.listen() == std::errc::not_enough_memory);
        BOOST_TEST(f.fired());
        // Not latched: registered_events stayed 0, so a second listen
        // re-registers (kqueue_scheduler::register_descriptor).
        BOOST_TEST(!acc.listen());
    }

    void testAcceptFails()
    {
        io_context ioc(kqueue);
        tcp_acceptor acc(ioc, loopback());
        std::error_code aec, aec2;
        int leaked = 0;
        auto body  = [&]() -> capy::task<> {
            tcp_socket client(ioc), server(ioc);
            {
                auto [ec] = co_await client.connect(acc.local_endpoint());
                BOOST_TEST(!ec);
            }
            {
                // EINTR is retried inside accept_policy, then the real
                // accept succeeds (accept_policy::do_accept).
                fault_scope f(accept_call, EINTR);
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
                // The faulted accept never ran, so the queued connection
                // survives for the retry below.
                fault_scope f(accept_call, ECONNABORTED);
                auto [ec] = co_await acc.accept(server);
                aec       = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!server.is_open());
            }
            {
                auto [ec] = co_await acc.accept(server);
                BOOST_TEST(!ec);
            }
            server.close();
            client2.close();
            {
                // The accepted fd fails to register: the impl is
                // destroyed, which closes it, and the error is reported
                // (reactor_acceptor_impl::accept).
                tcp_socket client3(ioc);
                auto [cec] = co_await client3.connect(acc.local_endpoint());
                BOOST_TEST(!cec);
                int before = open_fds();
                fault_scope f(sys::kevent, ENOMEM);
                auto [ec] = co_await acc.accept(server);
                aec2      = ec;
                leaked    = open_fds() - before;
                BOOST_TEST(f.fired());
                BOOST_TEST(!server.is_open());
                client3.close();
            }
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(aec == std::errc::connection_aborted);
        BOOST_TEST(aec2 == std::errc::not_enough_memory);
        BOOST_TEST_EQ(leaked, 0);
    }

    void testAcceptConfigureFails()
    {
        io_context ioc(kqueue);
        tcp_acceptor acc(ioc, loopback());
        std::error_code fcntl_ecs[3], sockopt_ec;
        int fcntl_leaked[3] = {}, sockopt_leaked = 0;
        auto body = [&]() -> capy::task<> {
            // Each failure closes the descriptor accept() already
            // handed back, consuming the queued connection, so every
            // iteration needs a client of its own.
            for (unsigned nth = 1; nth <= 3; ++nth)
            {
                tcp_socket c(ioc), s(ioc);
                {
                    auto [ec] = co_await c.connect(acc.local_endpoint());
                    BOOST_TEST(!ec);
                }
                int before = open_fds();
                // Armed after the connect, so 1..3 are the F_GETFL,
                // F_SETFL and F_SETFD accept_policy makes on the
                // accepted fd (accept_policy::do_accept).
                fault_scope f(sys::fcntl, EINVAL, nth);
                auto [ec]             = co_await acc.accept(s);
                fcntl_ecs[nth - 1]    = ec;
                fcntl_leaked[nth - 1] = open_fds() - before;
                BOOST_TEST(f.fired());
                BOOST_TEST(!s.is_open());
                c.close();
            }
            {
                tcp_socket c(ioc), s(ioc);
                {
                    auto [ec] = co_await c.connect(acc.local_endpoint());
                    BOOST_TEST(!ec);
                }
                int before = open_fds();
                // SO_NOSIGPIPE on the accepted fd, fatal for the
                // same reason (accept_policy::do_accept).
                fault_scope f(sys::setsockopt, ENOPROTOOPT);
                auto [ec]      = co_await acc.accept(s);
                sockopt_ec     = ec;
                sockopt_leaked = open_fds() - before;
                BOOST_TEST(f.fired());
                BOOST_TEST(!s.is_open());
                c.close();
            }
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        for (unsigned i = 0; i < 3; ++i)
        {
            BOOST_TEST(fcntl_ecs[i] == std::errc::invalid_argument);
            BOOST_TEST_EQ(fcntl_leaked[i], 0);
        }
        BOOST_TEST(sockopt_ec == std::errc::no_protocol_option);
        BOOST_TEST_EQ(sockopt_leaked, 0);
    }

    void testRunLoopFaults()
    {
        // The run loop runs the posted task before its first wait, and
        // arming the delay triggers the user event, so nth 1 is that
        // trigger and nth 2 is the wait.
        {
            io_context ioc(kqueue);
            fault_scope f(sys::kevent, EINTR, 2);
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
            // Any other errno leaves run() through an exception
            // (kqueue_scheduler::run_task).
            io_context ioc(kqueue);
            fault_scope f(sys::kevent, EBADF, 2);
            auto body = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(1));
            };
            capy::run_async(ioc.get_executor())(body());
            expect_system_error(
                [&] { ioc.run(); }, std::errc::bad_file_descriptor);
            BOOST_TEST(f.fired());
        }
    }

    /* A NOTE_TRIGGER that never left has to be retried, not swallowed.

       `user_event_armed_` is set before the kevent, so it stands for a
       trigger queued on the kqueue. A kevent that failed queued none:
       leaving the flag set would coalesce every later interrupt into a
       wake that does not exist, and a wait only an interrupt could end
       would never end. The second arm is the observable — it can only
       fire if the second interrupt actually reached kevent.
    */
    void testInterruptTriggerFails()
    {
        io_context ioc(kqueue);
        {
            // stop() reaches NOTE_TRIGGER with no other kevent call in
            // between, and it interrupts only on the transition, so each
            // stop below is one kevent.
            fault_scope first(sys::kevent, EIO, 1);
            fault_scope second(sys::kevent, EIO, 2);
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

    void testSignalReaderRegisterFails()
    {
        in_child([] {
            io_context ioc(kqueue);
            signal_set ss(ioc);
            std::error_code ec;
            bool fired = false;
            {
                // The self-pipe's pipe() and six fcntl() calls come
                // first; the kevent is the reader registration
                // (posix_signal_service::add_signal).
                fault_scope f(sys::kevent, ENOMEM);
                ec    = ss.add(SIGUSR2);
                fired = f.fired();
            }
            // Not latched: the next add retries the registration.
            return fired && ec == std::errc::not_enough_memory &&
                !ss.add(SIGUSR2) && !ss.clear();
        });
    }

    void testAcceptorAssignRegisterFails()
    {
        io_context ioc(kqueue);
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
            // Nothing else on the adopt path reaches kevent, so the
            // first call is the registration itself.
            fault_scope f(sys::kevent, ENOMEM);
            auto ec = acc.assign(h);
            BOOST_TEST(f.fired());
            BOOST_TEST_EQ(f.count(), 1u);
            BOOST_TEST(ec == std::errc::not_enough_memory);
        }
        // The rollback puts the acceptor back where it was and leaves
        // the caller owning the descriptor it passed in
        // (reactor_acceptor::init_and_register).
        BOOST_TEST(!acc.is_open());
        BOOST_TEST(native_socket_valid(h));
        BOOST_TEST_EQ(open_fds(), before);
        BOOST_TEST(!acc.assign(h));
        acc.close();
    }

    /* Registering the descriptor the reactor's own accept produced.

       An accept that runs inline registers from the initiator; one the
       reactor dispatches registers from the completion instead, which
       is a different arm with a rollback of its own. A first accept
       with no peer waiting reports EAGAIN and parks the operation, so
       the connection has to arrive afterwards for the retry to be the
       reactor's.
    */
    void testPostedAcceptRegisterFails()
    {
        io_context ioc(kqueue);
        tcp_acceptor acc(ioc, loopback());
        tcp_socket server(ioc);
        // A raw client: the library would add EVFILT_WRITE when its
        // connect parks, and that registration would take the fault.
        int const client = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(client >= 0);
        std::error_code aec;
        int leaked       = 0;
        unsigned calls   = 0;
        auto accept_body = [&]() -> capy::task<> {
            int const before = open_fds();
            // The acceptor's read filter is already registered, so the
            // next descriptor the kqueue is asked to add is the one the
            // reactor's retry accepts. Counting registrations rather
            // than kevent calls keeps the arm off the waits the run
            // loop makes while the connection is on its way.
            fault_scope f(sys::kevent_register, ENOMEM);
            auto [ec] = co_await acc.accept(server);
            aec       = ec;
            calls     = f.count();
            // The peer implementation owns the accepted descriptor by
            // then, so destroying it is what closes it.
            leaked = open_fds() - before;
            BOOST_TEST(f.fired());
        };
        auto connect_body = [&]() -> capy::task<> {
            sockaddr_in sa{};
            sa.sin_family      = AF_INET;
            sa.sin_port        = htons(acc.local_endpoint().port());
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            BOOST_TEST_EQ(
                ::connect(client, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)),
                0);
            co_return;
        };
        capy::run_async(ioc.get_executor())(accept_body());
        capy::run_async(ioc.get_executor())(connect_body());
        ioc.run();
        ::close(client);
        BOOST_TEST_EQ(calls, 1u);
        BOOST_TEST(aec == std::errc::not_enough_memory);
        BOOST_TEST(!server.is_open());
        BOOST_TEST_EQ(leaked, 0);
    }

    /* A refused EVFILT_WRITE fails only the write that asked for it.
       registered_events keeps no write bit, so the next write that
       parks adds the filter again
       (kqueue_scheduler::ensure_write_registered). The pair is adopted
       through assign, which adds only EVFILT_READ, so the write
       filter is the one add the arm can see.
    */
    void testParkedWriteRegisterFails()
    {
        io_context ioc(kqueue);
        local_stream_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        // Fill the path to b so the next write has to park; refill until
        // a pass after a pause sends nothing.
        char chunk[4096]{};
        int const fd = a.native_handle();
        for (bool sent = true; sent;)
        {
            sent = false;
            while (::send(fd, chunk, sizeof(chunk), MSG_DONTWAIT) > 0)
                sent = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        std::error_code first_ec, second_ec;
        std::size_t first_n = 1, second_n = 0;
        unsigned calls = 0;
        auto writer    = [&]() -> capy::task<> {
            {
                fault_scope f(sys::kevent_register, ENOMEM);
                auto [ec, n] = co_await a.write_some(
                    capy::const_buffer(chunk, sizeof(chunk)));
                first_ec = ec;
                first_n  = n;
                calls    = f.count();
            }
            auto [ec, n] =
                co_await a.write_some(capy::const_buffer(chunk, sizeof(chunk)));
            second_ec = ec;
            second_n  = n;
        };
        // Drains b once the second write has parked behind a filter
        // that registered.
        auto drainer = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            char sink[4096];
            while (::recv(b.native_handle(), sink, sizeof(sink), MSG_DONTWAIT) >
                   0)
            {
            }
        };
        capy::run_async(ioc.get_executor())(writer());
        capy::run_async(ioc.get_executor())(drainer());
        ioc.run();

        BOOST_TEST_EQ(calls, 1u);
        BOOST_TEST(first_ec == std::errc::not_enough_memory);
        BOOST_TEST_EQ(first_n, 0u);
        BOOST_TEST(a.is_open());
        BOOST_TEST(!second_ec);
        BOOST_TEST(second_n > 0u);
    }

    /* A write-only pipe whose EVFILT_READ is refused with EINVAL must
       fall back to EVFILT_WRITE rather than being marked unpollable.
       If both filters are refused with EINVAL, adoption succeeds
       unwatched and a parked wait fails with EOPNOTSUPP. Any other
       error on the fallback fails adoption and leaves the fd unowned.
    */
    void testWriteOnlyPipeRegisterFallback()
    {
        io_context ioc(kqueue);
        {
            int fds[2];
            BOOST_TEST_EQ(::pipe(fds), 0);
            posix_stream_descriptor d(ioc);
            {
                // Fail EVFILT_READ with EINVAL; EVFILT_WRITE succeeds.
                fault_scope f(sys::kevent_register, EINVAL, 1);
                auto ec = d.assign(fds[1]);
                BOOST_TEST(f.fired());
                BOOST_TEST_EQ(f.count(), 1u);
                BOOST_TEST(!ec);
            }

            // Fill the pipe so the next async write must park.
            int flags = ::fcntl(fds[1], F_GETFL, 0);
            BOOST_TEST(flags != -1);
            BOOST_TEST_EQ(::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK), 0);
            char chunk[4096]{};
            while (::write(fds[1], chunk, sizeof(chunk)) > 0)
            {
            }

            std::error_code wec;
            std::size_t wn = 0;
            auto writer    = [&]() -> capy::task<> {
                auto [ec, n] = co_await d.write_some(
                    capy::const_buffer(chunk, sizeof(chunk)));
                wec = ec;
                wn  = n;
            };
            auto drainer = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(10));
                int rflags = ::fcntl(fds[0], F_GETFL, 0);
                BOOST_TEST(rflags != -1);
                BOOST_TEST_EQ(
                    ::fcntl(fds[0], F_SETFL, rflags | O_NONBLOCK), 0);
                char sink[4096];
                while (::read(fds[0], sink, sizeof(sink)) > 0)
                {
                }
            };
            capy::run_async(ioc.get_executor())(writer());
            capy::run_async(ioc.get_executor())(drainer());
            ioc.run();
            ioc.restart();

            BOOST_TEST(!wec);
            BOOST_TEST(wn > 0u);
            ::close(fds[0]);
        }
        {
            // Both EVFILT_READ and EVFILT_WRITE refused with EINVAL:
            // adopted unwatched, so a wait that would park reports
            // EOPNOTSUPP.
            int fds[2];
            BOOST_TEST_EQ(::pipe(fds), 0);
            posix_stream_descriptor d(ioc);
            {
                fault_scope f1(sys::kevent_register, EINVAL, 1);
                fault_scope f2(sys::kevent_register, EINVAL, 2);
                auto ec = d.assign(fds[1]);
                BOOST_TEST(f1.fired());
                BOOST_TEST(f2.fired());
                BOOST_TEST(!ec);
            }
            std::error_code wec;
            auto waiter = [&]() -> capy::task<> {
                auto [ec] = co_await d.wait(wait_type::error);
                wec       = ec;
            };
            capy::run_async(ioc.get_executor())(waiter());
            ioc.run();
            ioc.restart();

            BOOST_TEST(wec == std::errc::operation_not_supported);
            ::close(fds[0]);
        }
        {
            // EVFILT_READ refused with EINVAL, EVFILT_WRITE fails with
            // ENOMEM: adoption fails and caller keeps the fd.
            int fds[2];
            BOOST_TEST_EQ(::pipe(fds), 0);
            int const before = open_fds();
            posix_stream_descriptor d(ioc);
            {
                fault_scope f1(sys::kevent_register, EINVAL, 1);
                fault_scope f2(sys::kevent_register, ENOMEM, 2);
                auto ec = d.assign(fds[1]);
                BOOST_TEST(f1.fired());
                BOOST_TEST(f2.fired());
                BOOST_TEST(ec == std::errc::not_enough_memory);
            }
            BOOST_TEST(!d.is_open());
            BOOST_TEST_EQ(open_fds(), before);
            ::close(fds[0]);
            ::close(fds[1]);
        }
    }

    void run()
    {
        if (skip_under_valgrind())
            return;
        testConstructorFails();
        testOpenFails();
        testAssignRegisterFails();
        testAcceptorRegisterFails();
        testAcceptorAssignRegisterFails();
        testAcceptFails();
        testPostedAcceptRegisterFails();
        testParkedWriteRegisterFails();
        testWriteOnlyPipeRegisterFallback();
        testAcceptConfigureFails();
        testRunLoopFaults();
        testInterruptTriggerFails();
        testSignalReaderRegisterFails();
    }
};

TEST_SUITE(kqueue_faults, "boost.corosio.fault.kqueue");

} // namespace boost::corosio::test::fault

#endif
