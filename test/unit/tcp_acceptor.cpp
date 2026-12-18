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
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/error.hpp>

#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/thread_pool.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <latch>
#include <memory_resource>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#ifndef _WIN32
// For the SO_REUSEPORT guard around testReusePort. The corosio public
// option header is platform-agnostic and does not expose this macro.
// netinet/in.h and unistd.h support the raw-socket backlog setup in
// testAcceptPendingConnection; fcntl.h supports the adoption tests.
#include <fcntl.h>
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#else
// Raw-socket backlog setup in testAcceptPendingConnection.
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <ws2tcpip.h> // sockaddr_in6, in6addr_loopback
#endif

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "test_utils.hpp"

namespace boost::corosio {
namespace {

using test::close_native_socket;
using test::invalid_native_socket;
using test::make_native_adoptable;
using test::make_native_socket;
using test::native_socket_valid;

// Fill a sockaddr_storage with a loopback address for `port`.
std::size_t
fill_loopback(sockaddr_storage& storage, std::uint16_t port, bool v6)
{
    storage = sockaddr_storage{};
    if (v6)
    {
        auto* sa6        = reinterpret_cast<sockaddr_in6*>(&storage);
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port   = htons(port);
        sa6->sin6_addr   = in6addr_loopback;
        return sizeof(sockaddr_in6);
    }
    auto* sa4            = reinterpret_cast<sockaddr_in*>(&storage);
    sa4->sin_family      = AF_INET;
    sa4->sin_port        = htons(port);
    sa4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return sizeof(sockaddr_in);
}

// Build the listening descriptor a socket-activation supervisor would
// hand over: bound, listening, and already in the mode the backend
// needs. Returns invalid_native_socket when the family is unusable.
native_handle_type
make_native_listener(bool v6, std::uint16_t& port)
{
    auto h = make_native_socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM);
    if (h == invalid_native_socket)
        return h;

    sockaddr_storage storage{};
    auto len = fill_loopback(storage, 0, v6);
#if BOOST_COROSIO_HAS_IOCP
    SOCKET s = static_cast<SOCKET>(h);
    if (::bind(
            s, reinterpret_cast<sockaddr const*>(&storage),
            static_cast<int>(len)) != 0 ||
        ::listen(s, 4) != 0)
    {
        close_native_socket(h);
        return invalid_native_socket;
    }
    int name_len = static_cast<int>(sizeof(storage));
#else
    int s = static_cast<int>(h);
    if (::bind(
            s, reinterpret_cast<sockaddr const*>(&storage),
            static_cast<socklen_t>(len)) != 0 ||
        ::listen(s, 4) != 0)
    {
        close_native_socket(h);
        return invalid_native_socket;
    }
    socklen_t name_len = sizeof(storage);
#endif
    storage = sockaddr_storage{};
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&storage), &name_len) != 0)
    {
        close_native_socket(h);
        return invalid_native_socket;
    }
    port = v6
        ? ntohs(reinterpret_cast<sockaddr_in6 const*>(&storage)->sin6_port)
        : ntohs(reinterpret_cast<sockaddr_in const*>(&storage)->sin_port);

    make_native_adoptable(h);
    return h;
}

// Blocking connect: on loopback the handshake completes against the
// listen backlog without the io_context running.
bool
native_connect_loopback(native_handle_type h, std::uint16_t port, bool v6)
{
    sockaddr_storage storage{};
    auto len = fill_loopback(storage, port, v6);
#if BOOST_COROSIO_HAS_IOCP
    return ::connect(
               static_cast<SOCKET>(h),
               reinterpret_cast<sockaddr const*>(&storage),
               static_cast<int>(len)) == 0;
#else
    return ::connect(
               static_cast<int>(h), reinterpret_cast<sockaddr const*>(&storage),
               static_cast<socklen_t>(len)) == 0;
#endif
}

// Write one byte without the io_context, so the peer's completion is
// already waiting when the next run starts.
bool
native_send_byte(native_handle_type h)
{
    char const b = 'x';
#if BOOST_COROSIO_HAS_IOCP
    return ::send(static_cast<SOCKET>(h), &b, 1, 0) == 1;
#else
    return ::send(static_cast<int>(h), &b, 1, 0) == 1;
#endif
}

// Take ownership of a released listener the way a caller would: clear
// the non-blocking flag the library set, then accept.
native_handle_type
native_accept_blocking(native_handle_type h)
{
#if BOOST_COROSIO_HAS_IOCP
    return static_cast<native_handle_type>(
        ::accept(static_cast<SOCKET>(h), nullptr, nullptr));
#else
    int fd    = static_cast<int>(h);
    int flags = ::fcntl(fd, F_GETFL);
    ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    return static_cast<native_handle_type>(::accept(fd, nullptr, nullptr));
#endif
}

// Accept without blocking, as a library that owns the listener does
// once a wait reports it readable.
native_handle_type
native_try_accept(native_handle_type h)
{
#if BOOST_COROSIO_HAS_IOCP
    u_long nonblocking = 1;
    ::ioctlsocket(static_cast<SOCKET>(h), FIONBIO, &nonblocking);
    return static_cast<native_handle_type>(
        ::accept(static_cast<SOCKET>(h), nullptr, nullptr));
#else
    return static_cast<native_handle_type>(
        ::accept(static_cast<int>(h), nullptr, nullptr));
#endif
}

} // namespace

// Acceptor-specific tests
// Focus: acceptor construction, basic interface, and cancellation
//
// Tests are templated on the context type to run with all available backends.

template<auto Backend>
struct tcp_acceptor_test
{
    void testConstruction()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        // Acceptor should not be open initially
        BOOST_TEST_EQ(acc.is_open(), false);
    }

    void testListen()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(acc.is_open(), true);

        // Close it
        acc.close();
        BOOST_TEST_EQ(acc.is_open(), false);
    }

    void testOptions()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto opt = test::must(acc.get_option<socket_option::reuse_address>());
        BOOST_TEST(opt.value());
        acc.close();

        tcp_acceptor closed(ioc);
        BOOST_TEST(
            closed.set_option(socket_option::reuse_address(true)) ==
            std::errc::bad_file_descriptor);
        auto [closed_gec, closed_gopt] =
            closed.get_option<socket_option::reuse_address>();
        BOOST_TEST(closed_gec == std::errc::bad_file_descriptor);
        BOOST_TEST(!closed_gopt.value());
    }

    void testMoveConstruct()
    {
        io_context ioc(Backend);
        tcp_acceptor acc1(ioc);
        BOOST_TEST(!acc1.open());
        test::must_ok(acc1.set_option(socket_option::reuse_address(true)));
        auto ec = acc1.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc1.listen();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(acc1.is_open(), true);

        // Move construct
        tcp_acceptor acc2(std::move(acc1));
        BOOST_TEST_EQ(acc1.is_open(), false);
        BOOST_TEST_EQ(acc2.is_open(), true);

        acc2.close();
    }

    void testMoveAssign()
    {
        io_context ioc(Backend);
        tcp_acceptor acc1(ioc);
        tcp_acceptor acc2(ioc);
        BOOST_TEST(!acc1.open());
        test::must_ok(acc1.set_option(socket_option::reuse_address(true)));
        auto ec = acc1.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc1.listen();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(acc1.is_open(), true);
        BOOST_TEST_EQ(acc2.is_open(), false);

        // Move assign
        acc2 = std::move(acc1);
        BOOST_TEST_EQ(acc1.is_open(), false);
        BOOST_TEST_EQ(acc2.is_open(), true);

        acc2.close();
    }

    // Cancellation Tests

    // cancel() aborts the pending accept but leaves the acceptor
    // listening: a later accept must still take the next connection.
    void testAcceptAfterCancel()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        endpoint ep(ipv4_address::loopback(), acc.local_endpoint().port());

        tcp_socket s1(ioc);
        std::error_code ec1;
        bool done1 = false;
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec,
               bool& done) -> capy::task<> {
                auto [e] = co_await a.accept(s);
                ec       = e;
                done     = true;
            }(acc, s1, ec1, done1));
        std::ignore = ioc.poll();
        acc.cancel();
        ioc.restart();
        std::ignore = ioc.run();
        BOOST_TEST(done1);
        BOOST_TEST(ec1 == capy::cond::canceled);

        tcp_socket s2(ioc);
        tcp_socket client(ioc);
        std::error_code ec2;
        bool done2 = false;
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec,
               bool& done) -> capy::task<> {
                auto [e] = co_await a.accept(s);
                ec       = e;
                done     = true;
            }(acc, s2, ec2, done2));
        capy::run_async(ex)([](tcp_socket& c, endpoint e) -> capy::task<> {
            std::ignore = co_await c.connect(e);
        }(client, ep));

        // Bounds a hang, not a timing assertion.
        ioc.restart();
        while (!done2 && ioc.run_one_for(std::chrono::seconds(5)) != 0)
        {
        }
        BOOST_TEST(done2);
        BOOST_TEST(!ec2);
        acc.close();
        ioc.restart();
        std::ignore = ioc.run();
    }

    void testCancelAccept()
    {
        // Tests that cancel() properly cancels a pending accept operation.
        // The accept op's keepalive must hold the acceptor impl until
        // IOCP delivers the cancellation.
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        // These must outlive the coroutines
        bool accept_done = false;
        std::error_code accept_ec;
        tcp_socket peer(ioc);

        auto task = [&]() -> capy::task<> {
            // Launch accept that will block (no incoming connections)
            // Store lambda in variable to ensure it outlives the coroutine.
            auto nested_coro = [&acc, &peer, &accept_done,
                                &accept_ec]() -> capy::task<> {
                auto [ec]   = co_await acc.accept(peer);
                accept_ec   = ec;
                accept_done = true;
            };
            capy::run_async(ioc.get_executor())(nested_coro());

            // Wait then cancel
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
            acc.cancel();

            // Wait for accept to complete
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(accept_done);
            BOOST_TEST(accept_ec == capy::cond::canceled);
        };
        capy::run_async(ioc.get_executor())(task());

        ioc.run();
        acc.close();
    }

    // Destroy the io_context with an accept completion already queued.
    // Two listeners each have a connection waiting before the accepts
    // are posted, so the one handler the loop dispatches leaves the
    // other completion for the scheduler's shutdown to drain.
    void testDestroyWithQueuedAccept()
    {
        int resumed        = 0;
        int before_destroy = 0;
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            tcp_acceptor acc1(ioc), acc2(ioc);
            endpoint eps[2];
            tcp_acceptor* accs[2] = {&acc1, &acc2};
            for (int i = 0; i < 2; ++i)
            {
                BOOST_TEST(!accs[i]->open());
                test::must_ok(
                    accs[i]->set_option(socket_option::reuse_address(true)));
                BOOST_TEST(
                    !accs[i]->bind(endpoint(ipv4_address::loopback(), 0)));
                BOOST_TEST(!accs[i]->listen());
                eps[i] = endpoint(
                    ipv4_address::loopback(), accs[i]->local_endpoint().port());
            }

            tcp_socket c1(ioc), c2(ioc), s1(ioc), s2(ioc);
            auto connect_both = [&]() -> capy::task<> {
                std::ignore = co_await c1.connect(eps[0]);
                std::ignore = co_await c2.connect(eps[1]);
            };
            capy::run_async(ex)(connect_both());
            ioc.run();
            ioc.restart();

            auto accepter = [&](tcp_acceptor& a,
                                tcp_socket& s) -> capy::task<> {
                std::ignore = co_await a.accept(s);
                ++resumed;
            };
            capy::run_async(ex)(accepter(acc1, s1));
            capy::run_async(ex)(accepter(acc2, s2));
            std::ignore    = ioc.run_one();
            std::ignore    = ioc.run_one();
            std::ignore    = ioc.run_one();
            before_destroy = resumed;
        }
        BOOST_TEST_EQ(resumed, before_destroy);
    }

    // Destroy the io_context with an acceptor-wait completion already
    // queued. The acceptor wait has a handler of its own, distinct from
    // the accept's, and only its shutdown arm is reached this way.
    void testDestroyWithQueuedAcceptorWait()
    {
        int resumed        = 0;
        int before_destroy = 0;
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            tcp_acceptor acc1(ioc), acc2(ioc);
            endpoint eps[2];
            tcp_acceptor* accs[2] = {&acc1, &acc2};
            for (int i = 0; i < 2; ++i)
            {
                BOOST_TEST(!accs[i]->open());
                test::must_ok(
                    accs[i]->set_option(socket_option::reuse_address(true)));
                BOOST_TEST(
                    !accs[i]->bind(endpoint(ipv4_address::loopback(), 0)));
                BOOST_TEST(!accs[i]->listen());
                eps[i] = endpoint(
                    ipv4_address::loopback(), accs[i]->local_endpoint().port());
            }

            tcp_socket c1(ioc), c2(ioc);
            auto connect_both = [&]() -> capy::task<> {
                std::ignore = co_await c1.connect(eps[0]);
                std::ignore = co_await c2.connect(eps[1]);
            };
            capy::run_async(ex)(connect_both());
            ioc.run();
            ioc.restart();

            auto waiter = [&](tcp_acceptor& a) -> capy::task<> {
                std::ignore = co_await a.wait(wait_type::read);
                ++resumed;
            };
            capy::run_async(ex)(waiter(acc1));
            capy::run_async(ex)(waiter(acc2));
            std::ignore    = ioc.run_one();
            std::ignore    = ioc.run_one();
            std::ignore    = ioc.run_one();
            before_destroy = resumed;
        }
        BOOST_TEST_EQ(resumed, before_destroy);
    }

    // Destroy the io_context with a read still parked on a connected
    // socket; service shutdown must drain the parked operation
    // without resuming it.
    void testDestroyWithParkedRead()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        // Bind to loopback explicitly: connecting to a wildcard-bound
        // listener's 0.0.0.0 address only works on some platforms.
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());

        tcp_socket server(ioc);
        tcp_socket client(ioc);

        capy::run_async(ex)([](tcp_acceptor& a, tcp_socket& s) -> capy::task<> {
            std::ignore = co_await a.accept(s);
        }(acc, server));
        capy::run_async(ex)([](tcp_socket& s, endpoint e) -> capy::task<> {
            std::ignore = co_await s.connect(e);
        }(client, ep));
        ioc.run();
        BOOST_TEST(server.is_open());
        BOOST_TEST(client.is_open());

        ioc.restart();

        char buf[16];
        auto reader = [&]() -> capy::task<> {
            std::ignore = co_await server.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
        };
        capy::run_async(ex)(reader());

        std::ignore = ioc.run_one();
        BOOST_TEST_PASS();
    }

    void testDestroyListeningAcceptorKeepsOtherOps()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        auto [server, client] = test::must(test::make_socket_pair(ioc));

        bool read_done = false;
        char buf[8];
        capy::run_async(ex)(
            [](tcp_socket& s, char* b, bool& done) -> capy::task<> {
                auto [ec, n] =
                    co_await s.read_some(capy::mutable_buffer(b, 8));
                done = !ec && n == 1;
            }(server, buf, read_done));
        ioc.restart();
        std::ignore = ioc.poll();
        BOOST_TEST(!read_done);

        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            std::ignore = ioc.poll();

            // The read's completion is now pending when the acceptor
            // goes away; tearing it down must not consume it.
            BOOST_TEST(native_send_byte(client.native_handle()));
        }

        ioc.restart();
        while (!read_done && ioc.run_one_for(std::chrono::seconds(5)) != 0)
        {
        }
        BOOST_TEST(read_done);
    }

    // An accept that completes inline under a stoppable token must not
    // leave its stop callback registered on an impl the pool recycles.
    void testInlineAcceptUnderStopTokenRecycles()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        std::stop_source src;
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            test::must_ok(acc.set_option(socket_option::reuse_address(true)));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            endpoint ep(ipv4_address::loopback(), acc.local_endpoint().port());

            // Both connections are pending before the accepts start, so
            // the second accept completes without parking.
            tcp_socket c1(ioc);
            tcp_socket c2(ioc);
            for (auto* c : {&c1, &c2})
                capy::run_async(ex)(
                    [](tcp_socket& s, endpoint e) -> capy::task<> {
                        std::ignore = co_await s.connect(e);
                    }(*c, ep));
            ioc.run();
            ioc.restart();

            tcp_socket s1(ioc);
            tcp_socket s2(ioc);
            bool accepted = false;
            capy::run_async(ex, src.get_token())(
                [](tcp_acceptor& a, tcp_socket& x, tcp_socket& y,
                   bool& done) -> capy::task<> {
                    auto [ec1] = co_await a.accept(x);
                    auto [ec2] = co_await a.accept(y);
                    done       = !ec1 && !ec2;
                }(acc, s1, s2, accepted));
            ioc.run();
            ioc.restart();
            BOOST_TEST(accepted);
        }

        // Pops the recycled impl; reuse() requires no armed stop callback.
        tcp_acceptor acc2(ioc);
        BOOST_TEST(!acc2.is_open());
    }

    void testCloseWhilePendingAccept()
    {
        // Tests that close() properly handles a pending accept operation.
        // This is the key test for the cancel/destruction race condition:
        // when close() is called, CancelIoEx is invoked, the tcp_socket is closed,
        // but the impl must stay alive until IOCP delivers the cancellation.
        // The accept op's keepalive ensures this.
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        tcp_socket peer(ioc);
        bool accept_done = false;
        std::error_code accept_ec;

        // Pattern from tcp_socket tests: run a single coroutine that manages
        // the nested coroutine and close operation
        auto task = [&ioc, &acc, &peer, &accept_done,
                     &accept_ec]() -> capy::task<> {
            // Store lambda in variable to ensure it outlives the coroutine.
            // Lambda coroutines capture 'this' by reference, so the lambda
            // must remain alive while the coroutine is suspended.
            auto nested_coro = [&acc, &peer, &accept_done,
                                &accept_ec]() -> capy::task<> {
                auto [ec]   = co_await acc.accept(peer);
                accept_ec   = ec;
                accept_done = true;
            };
            capy::run_async(ioc.get_executor())(nested_coro());

            // Wait then close the acceptor
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
            acc.close();

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(accept_done);
            BOOST_TEST(accept_ec == capy::cond::canceled);
        };
        capy::run_async(ioc.get_executor())(task());

        ioc.run();
    }

    void testListenV6()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(acc.is_open(), true);
        BOOST_TEST(acc.local_endpoint().is_v6());
        BOOST_TEST(acc.local_endpoint().port() != 0);

        acc.close();
        BOOST_TEST_EQ(acc.is_open(), false);
    }

    void testAcceptV6()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        bool accept_done  = false;
        bool connect_done = false;
        std::error_code accept_ec, connect_ec;

        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
                done      = true;
            }(acc, peer, accept_ec, accept_done));

        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv6_address::loopback(), port), connect_ec,
                           connect_done));

        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(connect_done);
        BOOST_TEST(!connect_ec);

        // Both endpoints should be IPv6
        BOOST_TEST(peer.local_endpoint().is_v6());
        BOOST_TEST(peer.remote_endpoint().is_v6());

        peer.close();
        client.close();
        acc.close();
    }

    // Custom socket option that delegates to TCP_NODELAY while recording
    // the address family tcp_socket::get_option/set_option passes to it.
    struct family_probe_option
    {
        mutable family seen = family::v4;
        socket_option::no_delay inner;

        int level(family f) const noexcept
        {
            seen = f;
            return inner.level(f);
        }
        int name(family f) const noexcept
        {
            return inner.name(f);
        }
        void* data(family f) noexcept
        {
            return inner.data(f);
        }
        void const* data(family f) const noexcept
        {
            return inner.data(f);
        }
        std::size_t size(family f) const noexcept
        {
            return inner.size(f);
        }
        void resize(family f, std::size_t n) noexcept
        {
            inner.resize(f, n);
        }
    };

    void testAcceptedV6Family()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv6_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        std::error_code accept_ec, connect_ec;
        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s,
               std::error_code& ec_out) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
            }(acc, peer, accept_ec));
        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep,
               std::error_code& ec_out) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
            }(client, endpoint(ipv6_address::loopback(), port), connect_ec));

        ioc.run();
        BOOST_TEST(!accept_ec);
        BOOST_TEST(!connect_ec);

        auto [get_ec, probed] = peer.get_option<family_probe_option>();
        BOOST_TEST(!get_ec);
        BOOST_TEST(probed.seen == family::v6);

        family_probe_option set_probe{};
        BOOST_TEST(!peer.set_option(set_probe));
        BOOST_TEST(set_probe.seen == family::v6);

        peer.close();
        client.close();
        acc.close();
    }

    void testAcceptV6WithoutCachedLocalEndpoint()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));

        // Bind the native handle directly so acc.local_endpoint() remains
        // the default IPv4 endpoint while the acceptor's family is IPv6.
        sockaddr_storage storage{};
        auto len = fill_loopback(storage, 0, /*v6=*/true);
#if BOOST_COROSIO_HAS_IOCP
        auto s = static_cast<SOCKET>(acc.native_handle());
        BOOST_TEST_EQ(
            ::bind(
                s, reinterpret_cast<sockaddr const*>(&storage),
                static_cast<int>(len)),
            0);
        int name_len = static_cast<int>(sizeof(storage));
#else
        auto s = static_cast<int>(acc.native_handle());
        BOOST_TEST_EQ(
            ::bind(
                s, reinterpret_cast<sockaddr const*>(&storage),
                static_cast<socklen_t>(len)),
            0);
        socklen_t name_len = static_cast<socklen_t>(sizeof(storage));
#endif
        BOOST_TEST_EQ(
            ::getsockname(
                s, reinterpret_cast<sockaddr*>(&storage), &name_len),
            0);
        auto port = ntohs(
            reinterpret_cast<sockaddr_in6 const*>(&storage)->sin6_port);
        BOOST_TEST(port != 0);

        BOOST_TEST(!acc.listen());

        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        std::error_code accept_ec, connect_ec;
        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s,
               std::error_code& ec_out) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
            }(acc, peer, accept_ec));
        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep,
               std::error_code& ec_out) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
            }(client, endpoint(ipv6_address::loopback(), port), connect_ec));

        ioc.run();
        BOOST_TEST(!accept_ec);
        BOOST_TEST(!connect_ec);
        BOOST_TEST(peer.local_endpoint().is_v6());
        BOOST_TEST(peer.remote_endpoint().is_v6());

        auto [get_ec, probed] = peer.get_option<family_probe_option>();
        BOOST_TEST(!get_ec);
        BOOST_TEST(probed.seen == family::v6);

        peer.close();
        client.close();
        acc.close();
    }

    void testAcceptReturning()
    {
        // Returning overload: accept() yields the peer socket directly,
        // associated with the acceptor's execution context.
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        tcp_socket client(ioc);

        bool accept_done    = false;
        bool connect_done   = false;
        bool peer_local_v6  = false;
        bool peer_remote_v6 = false;
        std::error_code accept_ec, connect_ec;

        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, std::error_code& ec_out, bool& done,
               bool& local_v6, bool& remote_v6) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                ec_out          = ec;
                if (!ec)
                {
                    local_v6  = peer.local_endpoint().is_v6();
                    remote_v6 = peer.remote_endpoint().is_v6();
                }
                done = true;
            }(acc, accept_ec, accept_done, peer_local_v6, peer_remote_v6));

        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv6_address::loopback(), port), connect_ec,
                           connect_done));

        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(connect_done);
        BOOST_TEST(!connect_ec);
        BOOST_TEST(peer_local_v6);
        BOOST_TEST(peer_remote_v6);

        client.close();
        acc.close();
    }

    void testDualStackAccept()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        // Default v6only=false gives dual-stack
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv6_address::any(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        bool accept_done  = false;
        bool connect_done = false;
        std::error_code accept_ec, connect_ec;

        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
                done      = true;
            }(acc, peer, accept_ec, accept_done));

        // Connect with IPv4 client to the dual-stack listener
        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv4_address::loopback(), port), connect_ec,
                           connect_done));

        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(connect_done);
        BOOST_TEST(!connect_ec);

        // Peer remote endpoint is IPv6 (IPv4-mapped)
        BOOST_TEST(peer.remote_endpoint().is_v6());

        peer.close();
        client.close();
        acc.close();
    }

    // A wildcard-bound acceptor must report the address the peer
    // reached, not the wildcard. accept_first parks the accept before
    // the connection exists; otherwise waiting for readability first
    // lets accept() complete inline.
    void testAcceptedLocalEndpointOfWildcard(
        ip_address bind_addr,
        ip_address connect_addr,
        ip_address expected,
        bool accept_first)
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(bind_addr.is_v6() ? family::v6 : family::v4));
        BOOST_TEST(!acc.bind(endpoint(bind_addr, 0)));
        BOOST_TEST(!acc.listen());
        auto const port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        tcp_socket client(ioc);
        std::error_code accept_ec, connect_ec;
        bool accepted = false;

        auto do_accept = [&]() -> capy::task<> {
            auto [ec] = co_await acc.accept(peer);
            accept_ec = ec;
            accepted  = true;
        };
        auto do_connect = [&]() -> capy::task<> {
            auto [ec]  = co_await client.connect(endpoint(connect_addr, port));
            connect_ec = ec;
            if (accept_first || ec)
                co_return;
            auto [wec] = co_await acc.wait(wait_type::read);
            if (!wec)
                co_await do_accept();
        };

        auto ex = ioc.get_executor();
        if (accept_first)
            capy::run_async(ex)(do_accept());
        capy::run_async(ex)(do_connect());
        ioc.run();

        BOOST_TEST(!connect_ec);
        BOOST_TEST(accepted);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(peer.local_endpoint() == endpoint(expected, port));
    }

    void testAcceptedLocalEndpointOfWildcard()
    {
        auto const v4_loopback = ip_address(ipv4_address::loopback());
        auto const v6_loopback = ip_address(ipv6_address::loopback());
        auto const v4_mapped_loopback =
            ip_address(test::must(make_ipv6_address("::ffff:127.0.0.1")));
        auto const v4_mapped_any =
            ip_address(test::must(make_ipv6_address("::ffff:0.0.0.0")));

        for (bool accept_first : {false, true})
        {
            testAcceptedLocalEndpointOfWildcard(
                ipv4_address::any(), v4_loopback, v4_loopback, accept_first);
            testAcceptedLocalEndpointOfWildcard(
                ipv6_address::any(), v6_loopback, v6_loopback, accept_first);
            testAcceptedLocalEndpointOfWildcard(
                ipv6_address::any(), v4_loopback, v4_mapped_loopback,
                accept_first);
            testAcceptedLocalEndpointOfWildcard(
                v4_mapped_any, v4_loopback, v4_mapped_loopback, accept_first);
            testAcceptedLocalEndpointOfWildcard(
                v4_loopback, v4_loopback, v4_loopback, accept_first);
        }
    }

    void testV6OnlyAccept()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        // Explicit v6only restricts to IPv6
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        test::must_ok(acc.set_option(socket_option::v6_only(true)));
        auto ec = acc.bind(endpoint(ipv6_address::any(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        bool connect_done = false;
        std::error_code connect_ec;

        auto ex = ioc.get_executor();

        // IPv4 connect should be refused
        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv4_address::loopback(), port), connect_ec,
                           connect_done));

        // Cancel lingering accept after connect completes
        auto cancel_task = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(200));
            acc.cancel();
        };
        capy::run_async(ex)(cancel_task());

        ioc.run();

        BOOST_TEST(connect_done);
        BOOST_TEST(connect_ec); // Should fail (connection refused)

        acc.close();
        client.close();
    }

    void testOpenThenListen()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        BOOST_TEST_EQ(acc.is_open(), true);

        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        BOOST_TEST(acc.local_endpoint().port() != 0);

        // Accept a connection to verify the acceptor works
        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        bool accept_done  = false;
        bool connect_done = false;
        std::error_code accept_ec, connect_ec;

        auto port = acc.local_endpoint().port();
        auto ex   = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
                done      = true;
            }(acc, peer, accept_ec, accept_done));

        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv4_address::loopback(), port), connect_ec,
                           connect_done));

        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(connect_done);
        BOOST_TEST(!connect_ec);

        peer.close();
        client.close();
        acc.close();
    }

#ifdef SO_REUSEPORT
    void testReusePort()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        test::must_ok(acc.set_option(socket_option::reuse_port(true)));

        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        BOOST_TEST(acc.local_endpoint().port() != 0);

        // Verify the option took effect
        auto opt = test::must(acc.get_option<socket_option::reuse_port>());
        BOOST_TEST(opt.value());

        acc.close();
    }
#endif

    void testOpenIdempotent()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        BOOST_TEST_EQ(acc.is_open(), true);

        // Second open should be a no-op
        BOOST_TEST(!acc.open());
        BOOST_TEST_EQ(acc.is_open(), true);

        acc.close();
    }

    void testConvenienceConstructor()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc, endpoint(0));

        BOOST_TEST_EQ(acc.is_open(), true);
        BOOST_TEST(acc.local_endpoint().port() != 0);

        acc.close();
    }

    void testConvenienceConstructorIPv6()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc, endpoint(ipv6_address::loopback(), 0));

        BOOST_TEST_EQ(acc.is_open(), true);
        BOOST_TEST(acc.local_endpoint().is_v6());
        BOOST_TEST(acc.local_endpoint().port() != 0);

        acc.close();
    }

    void testBindThenListen()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        auto port = acc.local_endpoint().port();
        BOOST_TEST(port != 0);

        // Verify by accepting a connection
        tcp_socket peer(ioc);
        tcp_socket client(ioc);

        bool accept_done  = false;
        bool connect_done = false;
        std::error_code accept_ec, connect_ec;

        auto ex = ioc.get_executor();
        capy::run_async(ex)(
            [](tcp_acceptor& a, tcp_socket& s, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                ec_out    = ec;
                done      = true;
            }(acc, peer, accept_ec, accept_done));

        capy::run_async(ex)(
            [](tcp_socket& s, endpoint ep, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                auto [ec] = co_await s.connect(ep);
                ec_out    = ec;
                done      = true;
            }(client, endpoint(ipv4_address::loopback(), port), connect_ec,
                           connect_done));

        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(connect_done);
        BOOST_TEST(!connect_ec);

        peer.close();
        client.close();
        acc.close();
    }

    void testBindClosedAcceptor()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(
            acc.bind(endpoint(ipv4_address::loopback(), 0)) ==
            std::errc::bad_file_descriptor);
    }

    void testBindAddressInUse()
    {
        io_context ioc(Backend);

        tcp_acceptor acc1(ioc);
        BOOST_TEST(!acc1.open());
        test::must_ok(acc1.set_option(socket_option::reuse_address(true)));
        auto ec = acc1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto port = acc1.local_endpoint().port();

        tcp_acceptor acc2(ioc);
        BOOST_TEST(!acc2.open());
        ec = acc2.bind(endpoint(ipv4_address::loopback(), port));
        // make_err normalizes WSAEADDRINUSE, so the condition compares
        // portably on every toolchain.
        BOOST_TEST(ec == std::errc::address_in_use);

        acc1.close();
        acc2.close();
    }

    void testBindError()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(!acc.open());

        // Bind to an address not assigned to any local interface
        auto ec =
            acc.bind(endpoint(test::must(make_ipv4_address("1.2.3.4")), 0));
        BOOST_TEST(ec == std::errc::address_not_available);

        acc.close();
    }

    void testListenClosed()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST(acc.listen() == std::errc::bad_file_descriptor);
    }

    void testClosedAcceptorAccessors()
    {
        // cancel() and local_endpoint() on a closed acceptor must
        // return without throwing (early return on !is_open()).
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        BOOST_TEST_EQ(acc.is_open(), false);

        acc.cancel();
        BOOST_TEST_EQ(acc.is_open(), false);

        BOOST_TEST(acc.local_endpoint() == endpoint{});

        // close() on a closed acceptor is a no-op.
        acc.close();
        BOOST_TEST_EQ(acc.is_open(), false);
    }

    // accept()/wait() on a closed acceptor complete with
    // bad_file_descriptor instead of initiating on an invalid handle.
    void testOptionFailureReported()
    {
#if !BOOST_COROSIO_HAS_IOCP
        // The IOCP acceptor is created dual-stack, so IPV6_V6ONLY is
        // a valid option there even for a v4 open; the rejection is
        // only asserted where the listener is genuinely AF_INET.
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v4));

        auto const set_ec = acc.set_option(socket_option::v6_only(true));
        BOOST_TEST(bool(set_ec));

        auto [get_ec, get_opt] = acc.get_option<socket_option::v6_only>();
        BOOST_TEST(bool(get_ec));
        BOOST_TEST(!get_opt.value());
        acc.close();
#endif
    }

    void testConvenienceCtorBindFailureThrows()
    {
        io_context ioc(Backend);

        // Occupy a loopback port without SO_REUSEADDR conflicts
        tcp_acceptor holder(ioc);
        BOOST_TEST(!holder.open());
        BOOST_TEST(!holder.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!holder.listen());
        auto ep = holder.local_endpoint();

        // The convenience constructor surfaces the bind failure by
        // throwing system_error
        std::error_code caught;
        try
        {
            tcp_acceptor dup(ioc, ep);
        }
        catch (std::system_error const& e)
        {
            caught = e.code();
        }
        BOOST_TEST(caught == std::errc::address_in_use);
        holder.close();
    }

    void testMovedFromAcceptorValueAccept()
    {
        io_context ioc(Backend);
        tcp_acceptor a(ioc);
        tcp_acceptor b(std::move(a));

        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto [ec, peer] = co_await a.accept();
            BOOST_TEST(ec == std::errc::bad_file_descriptor);
            BOOST_TEST(!peer.is_open());
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void testClosedAcceptorOpsComplete()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        tcp_socket peer(ioc);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto [e1] = co_await acc.accept(peer);
            BOOST_TEST(e1 == std::errc::bad_file_descriptor);

            auto [e2, moved] = co_await acc.accept();
            BOOST_TEST(e2 == std::errc::bad_file_descriptor);

            auto [e3] = co_await acc.wait(wait_type::read);
            BOOST_TEST(e3 == std::errc::bad_file_descriptor);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    // Stop-token cancel of a parked accept. Unlike testCancelAccept
    // (acceptor-wide cancel()), this routes through the per-waiter
    // stop callback.
    void testStopTokenAccept()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        std::stop_source ss;
        tcp_socket peer(ioc);
        std::error_code accept_ec;
        bool accept_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [aec]  = co_await acc.accept(peer);
            accept_ec   = aec;
            accept_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(accept_ec == capy::cond::canceled);
    }

    // The socket-returning accept() overload carries its own cancel path;
    // cancel one in flight to reach its await_resume.
    void testStopTokenAcceptValue()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        std::stop_source ss;
        std::error_code accept_ec;
        bool accept_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            accept_ec        = aec;
            accept_done      = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(accept_ec == capy::cond::canceled);
    }

    // Accept a connection that is already queued in the listen backlog
    // before the io_context ever runs. The accept can then complete on
    // the immediate path instead of parking a waiter.
    void testAcceptPendingConnection()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        // Raw blocking connect: completes via the kernel's listen
        // backlog without the io_context running. The io_context above
        // has already initialized the socket layer.
#ifdef _WIN32
        SOCKET cfd = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(cfd != INVALID_SOCKET);
#else
        int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(cfd >= 0);
#endif
        sockaddr_in sa{};
        sa.sin_family      = AF_INET;
        sa.sin_port        = htons(port);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int crc =
            ::connect(cfd, reinterpret_cast<sockaddr const*>(&sa), sizeof(sa));
        BOOST_TEST_EQ(crc, 0);

        tcp_socket peer(ioc);
        std::error_code accept_ec;
        bool accept_done = false;

        auto acceptor_task = [&]() -> capy::task<> {
            auto [aec]  = co_await acc.accept(peer);
            accept_ec   = aec;
            accept_done = true;
        };
        capy::run_async(ex)(acceptor_task());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        BOOST_TEST(peer.is_open());
#ifdef _WIN32
        ::closesocket(cfd);
#else
        ::close(cfd);
#endif
    }

    // accept() on an open, bound, but non-listening socket fails with
    // an error code instead of hanging.
    void testAcceptWithoutListen()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);

        tcp_socket peer(ioc);
        std::error_code accept_ec;
        bool accept_done = false;

        auto acceptor_task = [&]() -> capy::task<> {
            auto [aec]  = co_await acc.accept(peer);
            accept_ec   = aec;
            accept_done = true;
        };
        capy::run_async(ex)(acceptor_task());

        // Watchdog: if the platform parks the accept instead of
        // failing it, retract it so the test reports the miss
        // instead of hanging the suite.
        auto watchdog = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(250));
            if (!accept_done)
                acc.cancel();
        };
        capy::run_async(ex)(watchdog());

        ioc.run();

        BOOST_TEST(accept_done);
        // Exact errno is platform-dependent (EINVAL on Linux); only
        // require that an error is reported.
        BOOST_TEST(accept_ec);
        BOOST_TEST(!peer.is_open());
    }

    // Destroy the io_context with an accept still parked; service
    // shutdown must release the waiter without resuming it.
    void testDestroyWithParkedAccept()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        tcp_socket peer(ioc);

        auto acceptor_task = [&]() -> capy::task<> {
            std::ignore = co_await acc.accept(peer);
        };
        capy::run_async(ex)(acceptor_task());

        // Run the coroutine to its parked suspension point only, then
        // fall off the end of the scope with the accept outstanding.
        std::ignore = ioc.run_one();
        BOOST_TEST_PASS();
    }

    void testNativeHandle()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        // Closed: returns the platform sentinel.
        BOOST_TEST(acc.native_handle() == invalid_native_socket);

        BOOST_TEST(!acc.open());
        BOOST_TEST(acc.native_handle() != invalid_native_socket);
        acc.close();
        BOOST_TEST(acc.native_handle() == invalid_native_socket);
    }

    // Drive one connect + accept + byte exchange through `acc`, which
    // must already be listening on the loopback `port`. Runs `ioc` to
    // completion; the connecting peer is spawned after the acceptor so
    // the accept is parked before the connect lands.
    bool acceptOneThrough(
        io_context& ioc, tcp_acceptor& acc, std::uint16_t port, bool v6)
    {
        tcp_socket client(ioc);
        bool done = false;

        auto server = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            BOOST_TEST(!aec);
            char in[8];
            auto [rec, rn] =
                co_await peer.read_some(capy::mutable_buffer(in, sizeof(in)));
            BOOST_TEST(!rec);
            done = (rn == 4);
        };
        auto sender = [&]() -> capy::task<> {
            auto [cec] = co_await client.connect(
                v6 ? endpoint(ipv6_address::loopback(), port)
                   : endpoint(ipv4_address::loopback(), port));
            BOOST_TEST(!cec);
            char const out[] = "ping";
            [[maybe_unused]] auto [wec, wn] =
                co_await client.write_some(capy::const_buffer(out, 4));
            BOOST_TEST(!wec);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(server());
        capy::run_async(ex)(sender());
        ioc.run();
        return done;
    }

    // Socket activation: adopt a natively created listening descriptor
    // and accept a corosio connection through it.
    void testAssignListeningSocket()
    {
        io_context ioc(Backend);

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(false, port);
        BOOST_TEST(lfd != invalid_native_socket);
        BOOST_TEST(port != 0);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.assign(lfd));
        BOOST_TEST(acc.is_open());
        BOOST_TEST(acc.native_handle() == lfd);
        BOOST_TEST_EQ(acc.local_endpoint().port(), port);

        BOOST_TEST(acceptOneThrough(ioc, acc, port, false));
    }

    // A wait for readability must observe a connection that was
    // already queued when the wait began: a shared or adopted
    // listener has history the reactor never saw.
    void testWaitReadPreexistingBacklog()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        // Queue a connection before any wait exists, then pump once
        // with nothing parked so an edge-triggered reactor has
        // already dispatched — and dropped — the readiness edge.
        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(client, port, false));
        std::ignore = ioc.poll();
        ioc.restart();

        std::error_code wait_ec;
        bool wait_done = false;

        // A reactor that misses pre-existing readiness parks the wait
        // forever, surfacing as a harness timeout; the run only returns
        // here once the wait completes on its own.
        auto waiter = [&]() -> capy::task<> {
            auto [wec] = co_await acc.wait(wait_type::read);
            wait_ec    = wec;
            wait_done  = true;
        };
        capy::run_async(ex)(waiter());
        ioc.run();
        ioc.restart();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);

        // The signalled connection is genuinely acceptable.
        bool accepted = false;
        auto server   = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            BOOST_TEST(!aec);
            accepted = !aec;
        };
        capy::run_async(ex)(server());
        ioc.run();
        BOOST_TEST(accepted);

        close_native_socket(client);
    }

    // The socket-activation shape of the same guarantee: the queued
    // connection predates the adoption itself.
    void testWaitReadAdoptedBacklog()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(false, port);
        BOOST_TEST(lfd != invalid_native_socket);

        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(client, port, false));

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.assign(lfd));
        BOOST_TEST(acc.is_open());

        // Pump once with nothing parked so the registration-time
        // readiness edge has already been dispatched and dropped.
        std::ignore = ioc.poll();
        ioc.restart();

        std::error_code wait_ec;
        bool wait_done = false;

        // A registration that misses the already-queued backlog parks
        // the wait forever, surfacing as a harness timeout; the run
        // only returns here once the wait completes on its own.
        auto waiter = [&]() -> capy::task<> {
            auto [wec] = co_await acc.wait(wait_type::read);
            wait_ec    = wec;
            wait_done  = true;
        };
        capy::run_async(ex)(waiter());
        ioc.run();
        ioc.restart();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);

        bool accepted = false;
        auto server   = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            BOOST_TEST(!aec);
            accepted = !aec;
        };
        capy::run_async(ex)(server());
        ioc.run();
        BOOST_TEST(accepted);

        close_native_socket(client);
    }

    // A read wait reports a connection without taking it, so a library
    // driving its own listener accepts natively after each wait. A wait
    // that consumed the connection would leave the native accept empty
    // and the next wait completing at once, forever.
    void testWaitReadLeavesConnectionForNativeAccept()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(false, port);
        BOOST_TEST(lfd != invalid_native_socket);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.assign(lfd));

        // One connection queued before the wait, one arriving while it
        // is in flight.
        native_handle_type clients[2] = {
            invalid_native_socket, invalid_native_socket};
        for (int i = 0; i < 2; ++i)
        {
            std::error_code wait_ec;
            bool wait_done = false;
            auto waiter    = [&]() -> capy::task<> {
                auto [wec] = co_await acc.wait(wait_type::read);
                wait_ec    = wec;
                wait_done  = true;
            };

            if (i == 0)
            {
                clients[i] = make_native_socket(AF_INET, SOCK_STREAM);
                BOOST_TEST(native_connect_loopback(clients[i], port, false));
            }
            capy::run_async(ex)(waiter());
            std::ignore = ioc.poll();
            ioc.restart();
            if (i == 1)
            {
                BOOST_TEST(!wait_done);
                clients[i] = make_native_socket(AF_INET, SOCK_STREAM);
                BOOST_TEST(native_connect_loopback(clients[i], port, false));
            }
            ioc.run();
            ioc.restart();

            BOOST_TEST(wait_done);
            BOOST_TEST(!wait_ec);

            auto peer = native_try_accept(acc.native_handle());
            BOOST_TEST(peer != invalid_native_socket);
            if (peer != invalid_native_socket)
                close_native_socket(peer);
        }

        for (auto c : clients)
            close_native_socket(c);
    }

    // A read wait completes only while an accept would not block. A
    // parked accept that takes the connection leaves the wait beside it
    // parked, and the next connection completes it.
    void testWaitReadBesideParkedAccept()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto port = acc.local_endpoint().port();

        tcp_socket peer(ioc);
        std::error_code aec, wec;
        bool accepted = false;
        bool waited   = false;
        auto accepter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.accept(peer);
            aec       = ec;
            accepted  = true;
        };
        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.wait(wait_type::read);
            wec       = ec;
            waited    = true;
        };
        capy::run_async(ex)(accepter());
        capy::run_async(ex)(waiter());
        std::ignore = ioc.poll();
        BOOST_TEST(!accepted);
        BOOST_TEST(!waited);

        auto first = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(native_connect_loopback(first, port, false));
        while (!accepted && ioc.run_one() != 0)
        {
        }
        std::ignore = ioc.poll();
        BOOST_TEST(accepted);
        BOOST_TEST(!aec);
        BOOST_TEST(peer.is_open());
        BOOST_TEST(!waited);

        auto second = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(native_connect_loopback(second, port, false));
        ioc.run();
        ioc.restart();
        BOOST_TEST(waited);
        BOOST_TEST(!wec);

        bool accepted_second = false;
        auto server          = [&]() -> capy::task<> {
            auto [ec, p]    = co_await acc.accept();
            accepted_second = !ec;
        };
        capy::run_async(ex)(server());
        ioc.run();
        BOOST_TEST(accepted_second);

        close_native_socket(first);
        close_native_socket(second);
    }

    // Writability carries no meaning for a listener; the wait must
    // fail the same way on every backend instead of completing
    // immediately on some and never on others.
    void testWaitWriteUnsupported()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        std::error_code wait_ec;
        bool wait_done = false;

        // The wait must fail synchronously with operation_not_supported;
        // a backend that instead parks the meaningless wait parks it
        // forever, surfacing as a harness timeout.
        auto waiter = [&]() -> capy::task<> {
            auto [wec] = co_await acc.wait(wait_type::write);
            wait_ec    = wec;
            wait_done  = true;
        };
        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == std::errc::operation_not_supported);
    }

    // assign() over a listening acceptor is refused and leaves its
    // armed accept machinery working on the held descriptor.
    void testAssignOverListeningAcceptor()
    {
        io_context ioc(Backend);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto old_port = acc.local_endpoint().port();

        // Pump once so the listen-time accept arming is live in the
        // kernel before the descriptor is swapped underneath it.
        std::ignore = ioc.poll();
        ioc.restart();

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(false, port);
        BOOST_TEST(lfd != invalid_native_socket);
        BOOST_TEST(port != old_port);

        auto held = acc.native_handle();
        BOOST_TEST(acc.assign(lfd) == error::already_open);
        BOOST_TEST(acc.native_handle() == held);
        BOOST_TEST_EQ(acc.local_endpoint().port(), old_port);
        close_native_socket(lfd);

        BOOST_TEST(acceptOneThrough(ioc, acc, old_port, false));
    }

    // release() then assign() on the SAME object: the released
    // descriptor's accept machinery must be retired before the adopted
    // one is armed.
    void testAssignAfterRelease()
    {
        io_context ioc(Backend);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        auto [rel_ec, released] = acc.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!acc.is_open());
        BOOST_TEST(released != invalid_native_socket);
        close_native_socket(released);

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(false, port);
        BOOST_TEST(lfd != invalid_native_socket);

        BOOST_TEST(!acc.assign(lfd));
        BOOST_TEST(acc.is_open());
        BOOST_TEST(acc.native_handle() == lfd);
        BOOST_TEST_EQ(acc.local_endpoint().port(), port);

        BOOST_TEST(acceptOneThrough(ioc, acc, port, false));
    }

    // release() then open()/bind()/listen() on the SAME object: the
    // shutdown state release() leaves behind must not follow the
    // acceptor onto its next descriptor, or every connection the
    // kernel hands back is dropped on arrival.
    void testListenAfterRelease()
    {
        io_context ioc(Backend);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);

        // Pump once so the listen-time accept arming is live in the
        // kernel before release() retires it.
        std::ignore = ioc.poll();
        ioc.restart();

        auto [rel_ec, released] = acc.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!acc.is_open());
        BOOST_TEST(released != invalid_native_socket);
        close_native_socket(released);

        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        BOOST_TEST(acc.is_open());
        auto port = acc.local_endpoint().port();
        BOOST_TEST(port != 0);

        BOOST_TEST(acceptOneThrough(ioc, acc, port, false));
    }

    // A second listen() on a live acceptor (backlog change) must not
    // fork the accept machinery: connections arriving afterwards
    // belong to the caller, not to a retired arming.
    void testListenTwiceKeepsAccepting()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        // Pump once so the first arming is live before the re-listen.
        std::ignore = ioc.poll();
        ioc.restart();

        ec = acc.listen(256);
        BOOST_TEST(!ec);

        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(client, port, false));

        std::error_code accept_ec;
        bool accept_done = false;

        // A retired arming stealing the connection parks the accept
        // forever, surfacing as a harness timeout; the run only returns
        // here once the accept completes on its own.
        auto server = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            accept_ec        = aec;
            accept_done      = true;
        };
        capy::run_async(ex)(server());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);

        close_native_socket(client);
    }

    // Connections a released listener had already delivered internally
    // must not surface from a later listener on the same object.
    void testReleaseDropsPreacceptedConnections()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port_a = acc.local_endpoint().port();

        // Queue a connection and pump so backends that accept ahead of
        // the user have taken it internally.
        auto stale = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(stale != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(stale, port_a, false));
        std::ignore = ioc.poll();
        ioc.restart();

        auto [rel_ec, released] = acc.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(released != invalid_native_socket);
        close_native_socket(released);
        close_native_socket(stale);

        // SO_REUSEADDR lets the kernel hand back the just-freed port_a;
        // retry the ephemeral re-bind until it differs so the accept
        // below can tell the new listener apart from the released one.
        auto port_b = port_a;
        for (int attempt = 0; attempt < 16 && port_b == port_a; ++attempt)
        {
            BOOST_TEST(!acc.open());
            test::must_ok(acc.set_option(socket_option::reuse_address(true)));
            ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
            BOOST_TEST(!ec);
            ec = acc.listen();
            BOOST_TEST(!ec);
            port_b = acc.local_endpoint().port();
            if (port_b == port_a)
            {
                auto [retry_ec, retry_h] = acc.release();
                BOOST_TEST(!retry_ec);
                close_native_socket(retry_h);
            }
        }
        BOOST_TEST(port_b != port_a);

        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(client, port_b, false));

        std::error_code accept_ec;
        std::uint16_t accepted_port = 0;
        bool accept_done            = false;

        // A stale pre-accepted connection surfacing here would satisfy
        // the accept with the wrong peer; a new listener that never
        // delivers parks it forever, surfacing as a harness timeout.
        auto server = [&]() -> capy::task<> {
            auto [aec, peer] = co_await acc.accept();
            accept_ec        = aec;
            accept_done      = true;
            if (!aec)
                accepted_port = peer.local_endpoint().port();
        };
        capy::run_async(ex)(server());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(!accept_ec);
        // The accepted connection belongs to the new listener.
        BOOST_TEST_EQ(accepted_port, port_b);

        close_native_socket(client);
    }

    // Rejection matrix: bad handle, wrong type, wrong family, self.
    void testAssignRejections()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        auto expect_error = [&](native_handle_type h) {
            BOOST_TEST(acc.assign(h));
        };

        expect_error(invalid_native_socket);
        BOOST_TEST(!acc.is_open());

        auto dg = make_native_socket(AF_INET, SOCK_DGRAM);
        BOOST_TEST(dg != invalid_native_socket);
        expect_error(dg);
        BOOST_TEST(native_socket_valid(dg)); // caller keeps it
        close_native_socket(dg);

#if BOOST_COROSIO_POSIX
        auto un = make_native_socket(AF_UNIX, SOCK_STREAM);
        BOOST_TEST(un != invalid_native_socket);
        expect_error(un);
        BOOST_TEST(native_socket_valid(un));
        close_native_socket(un);
#endif

        BOOST_TEST(!acc.open());
        expect_error(acc.native_handle());
        BOOST_TEST(acc.is_open());
        acc.close();
    }

    // release() hands the listening descriptor back; it still accepts.
    void testRelease()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        ec = acc.listen();
        BOOST_TEST(!ec);
        auto port = acc.local_endpoint().port();

        auto [rel_ec, released] = acc.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!acc.is_open());
        BOOST_TEST(released != invalid_native_socket);

        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        BOOST_TEST(native_connect_loopback(client, port, false));

        auto peer = native_accept_blocking(released);
        BOOST_TEST(peer != invalid_native_socket);

        close_native_socket(peer);
        close_native_socket(client);
        close_native_socket(released);
    }

    void testReleaseClosedFails()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);

        auto [ec, h] = acc.release();
        BOOST_TEST(ec == std::errc::bad_file_descriptor);
        BOOST_TEST(h == detail::invalid_native_handle);
    }

    // Adopting a v6 listener must seed the endpoint cache as v6: the
    // IOCP accept path sizes its address buffers from that cache.
    void testAssignV6Listener()
    {
        io_context ioc(Backend);

        std::uint16_t port = 0;
        auto lfd           = make_native_listener(true, port);
        if (lfd == invalid_native_socket)
            return; // no IPv6 loopback on this host

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.assign(lfd));
        BOOST_TEST(acc.is_open());
        BOOST_TEST(acc.local_endpoint().is_v6());
        BOOST_TEST_EQ(acc.local_endpoint().port(), port);

        BOOST_TEST(acceptOneThrough(ioc, acc, port, true));
    }

    void testAssignOnOpenIsAlreadyOpen()
    {
        io_context ioc(Backend);
        tcp_acceptor obj(ioc);
        BOOST_TEST(!obj.open(family::v4));
        auto held   = obj.native_handle();
        auto second = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(second != invalid_native_socket);
        make_native_adoptable(second);
        BOOST_TEST(obj.assign(second) == error::already_open);
        BOOST_TEST(obj.native_handle() == held);
        BOOST_TEST(native_socket_valid(second));
        close_native_socket(second);
    }

#if BOOST_COROSIO_POSIX
    // An accept that took a connection, but was queued to its context
    // rather than run, must close that connection when the context is
    // torn down without running it.
    void testQueuedAcceptClosesPeerOnTeardown()
    {
        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        bool resumed = false;
        {
            // No inline completion: the accept that takes the
            // connection is queued instead of resuming its awaiter.
            io_context_options opts;
            opts.inline_budget_max = 0;
            io_context a(Backend, opts);
            tcp_acceptor acc(a);
            BOOST_TEST(!acc.open());
            test::must_ok(acc.set_option(socket_option::reuse_address(true)));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            BOOST_TEST(native_connect_loopback(
                client, acc.local_endpoint().port(), false));
            // A connect can return before the connection reaches the
            // listen queue, so the accept would park instead of taking it.
            // Bounds a hang, not a timing assertion.
            pollfd lpfd{
                static_cast<int>(acc.native_handle()), POLLIN, 0};
            BOOST_TEST_EQ(::poll(&lpfd, 1, 5000), 1);

            capy::run_async(a.get_executor())(
                [](tcp_acceptor& acc, bool& r) -> capy::task<> {
                    std::ignore = co_await acc.accept();
                    r = true;
                }(acc, resumed));
            BOOST_TEST_EQ(a.poll_one(), 1u); // starts the accept
        }
        BOOST_TEST(!resumed);

        pollfd pfd{client, POLLIN, 0};
        BOOST_TEST_EQ(::poll(&pfd, 1, 5000), 1);
        ::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL) | O_NONBLOCK);
        char c;
        BOOST_TEST_EQ(::recv(client, &c, 1, 0), 0);
        close_native_socket(client);
    }
#endif

#if BOOST_COROSIO_POSIX
    // An accept that completed but whose awaiter is destroyed before it
    // resumes must not strand the accepted connection: the awaiter's
    // context queues the completion, and its teardown destroys the
    // frame without resuming it.
    void testAcceptedPeerClosedWhenAwaiterDestroyed(bool by_value)
    {
        io_context a(Backend);
        tcp_acceptor acc(a);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto const port = acc.local_endpoint().port();

        tcp_socket peer(a);
        auto client = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(client != invalid_native_socket);
        {
            io_context b(Backend);
            if (by_value)
                capy::run_async(b.get_executor())(
                    [](tcp_acceptor& acc) -> capy::task<> {
                        std::ignore = co_await acc.accept();
                    }(acc));
            else
                capy::run_async(b.get_executor())(
                    [](tcp_acceptor& acc, tcp_socket& p) -> capy::task<> {
                        std::ignore = co_await acc.accept(p);
                    }(acc, peer));
            std::ignore = b.poll(); // parks the accept on a's acceptor

            BOOST_TEST(native_connect_loopback(client, port, false));
            a.run(); // completes the accept into b's queue
        }

        // With the accepted socket closed, the client reads end of file;
        // a stranded one never becomes readable. Some stacks deliver the
        // close asynchronously, so readability is awaited, bounded only
        // to fail rather than hang.
        pollfd pfd{client, POLLIN, 0};
        BOOST_TEST_EQ(::poll(&pfd, 1, 5000), 1);
        ::fcntl(client, F_SETFL, ::fcntl(client, F_GETFL) | O_NONBLOCK);
        char c;
        BOOST_TEST_EQ(::recv(client, &c, 1, 0), 0);
        close_native_socket(client);
    }
#endif

    // An accept awaited from a non-io_context executor takes the deferring
    // branch. Its queued continuation must survive, and a second accept
    // started before it resumes must be refused.
    void testDeferredExecutorCompletion()
    {
        io_context ioc(Backend);
        capy::thread_pool pool(1);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        endpoint ep(ipv4_address::loopback(), acc.local_endpoint().port());

        std::latch started(1);
        std::latch hold(1);
        std::atomic<bool> c1_done{false};
        tcp_socket s1(ioc);
        tcp_socket s2(ioc);

        auto accepter = [](tcp_acceptor& a, tcp_socket& s,
                           std::atomic<bool>& done) -> capy::task<> {
            auto [ec] = co_await a.accept(s);
            done      = !ec;
        };
        auto connector = [](tcp_socket& c, endpoint e) -> capy::task<> {
            std::ignore = co_await c.connect(e);
        };

        // Awaited on the pool, so the completion takes the deferring path.
        capy::run_async(pool.get_executor())(accepter(acc, s1, c1_done));

        // Parked behind the first accept on the single worker: once this
        // runs, that accept has parked and suspended.
        capy::run_async(pool.get_executor())(
            [](std::latch& s, std::latch& h) -> capy::task<> {
                s.count_down();
                h.wait();
                co_return;
            }(started, hold));
        started.wait();

        // The completion queues the first accept's resume into the
        // parked pool and consumes the op.
        tcp_socket client1(ioc);
        capy::run_async(ioc.get_executor())(connector(client1, ep));
        ioc.run();
        ioc.restart();

        // The first accept is in flight until its caller resumes, so a
        // second one is refused instead of reusing the op the pool's
        // queued continuation came from.
        std::error_code second_ec;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, tcp_socket& s,
               std::error_code& out) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                out       = ec;
            }(acc, s2, second_ec));
        ioc.run();
        ioc.restart();
        BOOST_TEST(second_ec == std::errc::operation_in_progress);
        BOOST_TEST(!s2.is_open());

        hold.count_down();
        std::latch drained(1);
        capy::run_async(pool.get_executor())(
            [](std::latch& d) -> capy::task<> {
                d.count_down();
                co_return;
            }(drained));
        drained.wait();

        BOOST_TEST(c1_done.load());
        pool.join();
    }

    // A stop requested on another thread can claim a parked accept
    // while the context tears its acceptors down; the drain must still
    // find the accept the stop posts.
    void testAcceptStopRacingTeardown()
    {
        for (int round = 0; round < 50; ++round)
        {
            std::vector<std::stop_source> stops(8);
            std::atomic<bool> go{false};
            std::thread stopper;
            {
                io_context ioc(Backend);
                for (auto& src : stops)
                    capy::run_async(ioc.get_executor(), src.get_token())(
                        [](io_context& ioc) -> capy::task<> {
                            tcp_acceptor acc(ioc);
                            std::ignore = acc.open();
                            std::ignore = acc.bind(
                                endpoint(ipv4_address::loopback(), 0));
                            std::ignore = acc.listen();
                            tcp_socket peer(ioc);
                            std::ignore = co_await acc.accept(peer);
                        }(ioc));
                std::ignore = ioc.poll(); // parks every accept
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

    void run()
    {
        testAssignOnOpenIsAlreadyOpen();
        testConstruction();
        testListen();
        testOptions();
        testMoveConstruct();
        testMoveAssign();

        // Cancellation
        testCancelAccept();
        testAcceptAfterCancel();
        testAcceptStopRacingTeardown();
        testDeferredExecutorCompletion();
#if BOOST_COROSIO_POSIX
        testQueuedAcceptClosesPeerOnTeardown();
        testAcceptedPeerClosedWhenAwaiterDestroyed(false);
        testAcceptedPeerClosedWhenAwaiterDestroyed(true);
#endif
        testCloseWhilePendingAccept();
        testDestroyWithParkedAccept();
        testDestroyWithParkedRead();
        testInlineAcceptUnderStopTokenRecycles();
        testDestroyListeningAcceptorKeepsOtherOps();
        testDestroyWithQueuedAccept();
        testDestroyWithQueuedAcceptorWait();

        // IPv6
        testListenV6();
        testAcceptV6();
        testAcceptedV6Family();
        testAcceptV6WithoutCachedLocalEndpoint();
        testAcceptReturning();

        // Dual-stack
        testDualStackAccept();
        testV6OnlyAccept();
        testAcceptedLocalEndpointOfWildcard();

        // Fine-grained setup
        testOpenThenListen();
#ifdef SO_REUSEPORT
        testReusePort();
#endif
        testOpenIdempotent();

        // Convenience constructors
        testConvenienceConstructor();
        testConvenienceConstructorIPv6();

        // Explicit bind+listen flow
        testBindThenListen();
        testBindClosedAcceptor();
        testBindAddressInUse();
        testBindError();
        testListenClosed();
        testClosedAcceptorAccessors();
        testClosedAcceptorOpsComplete();
        testMovedFromAcceptorValueAccept();
        testOptionFailureReported();
        testConvenienceCtorBindFailureThrows();

        // Waiter lifecycle
        testStopTokenAccept();
        testStopTokenAcceptValue();
        testAcceptPendingConnection();
        testAcceptWithoutListen();

        // Descriptor adoption
        testNativeHandle();
        testAssignListeningSocket();
        testWaitReadPreexistingBacklog();
        testWaitReadAdoptedBacklog();
        testWaitReadLeavesConnectionForNativeAccept();
        testWaitReadBesideParkedAccept();
        testWaitWriteUnsupported();
        testAssignOverListeningAcceptor();
        testAssignAfterRelease();
        testListenAfterRelease();
        testListenTwiceKeepsAccepting();
        testReleaseDropsPreacceptedConnections();
        testAssignRejections();
        testRelease();
        testReleaseClosedFails();
        testAssignV6Listener();
        testMoveAcceptDirectAdopt();
    }

    void testMoveAcceptDirectAdopt()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));
        auto const ep = acc.local_endpoint();

        tcp_socket client(ioc);
        bool accepted = false;
        bool echoed   = false;

        auto server_task = [&]() -> capy::task<> {
            auto [ec, peer] = co_await acc.accept();
            BOOST_TEST(!ec);
            BOOST_TEST(peer.is_open());
            accepted = !ec && peer.is_open();
            if (accepted)
            {
                char buf[8]{};
                auto [rec, rn] = co_await peer.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                BOOST_TEST(!rec);
                BOOST_TEST_EQ(std::string_view(buf, rn), "ping");
                echoed = !rec && std::string_view(buf, rn) == "ping";
            }
            peer.close();
            acc.close();
        };
        auto client_task = [&]() -> capy::task<> {
            auto [ec] = co_await client.connect(ep);
            BOOST_TEST(!ec);
            if (!ec)
            {
                auto [wec, wn] =
                    co_await client.write_some(capy::const_buffer("ping", 4));
                BOOST_TEST(!wec);
                BOOST_TEST_EQ(wn, 4u);
            }
            client.close();
        };

        capy::run_async(ioc.get_executor())(server_task());
        capy::run_async(ioc.get_executor())(client_task());
        ioc.run();

        BOOST_TEST(accepted);
        BOOST_TEST(echoed);
    }
};

COROSIO_BACKEND_TESTS(tcp_acceptor_test, "boost.corosio.acceptor")

} // namespace boost::corosio
