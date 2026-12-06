//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/error.hpp>

#include <boost/corosio/family.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/delay.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <cstring>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <vector>
#include <tuple>

#if BOOST_COROSIO_POSIX
// Raw socket creation for the assign()/release() adoption tests.
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#else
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

// Bind to an ephemeral loopback port and report it.
bool
native_bind_loopback(native_handle_type h, bool v6, std::uint16_t& port_out)
{
    sockaddr_storage storage{};
    std::size_t len = fill_loopback(storage, 0, v6);
#if BOOST_COROSIO_HAS_IOCP
    SOCKET s = static_cast<SOCKET>(h);
    if (::bind(
            s, reinterpret_cast<sockaddr const*>(&storage),
            static_cast<int>(len)) != 0)
        return false;
    int name_len = static_cast<int>(sizeof(storage));
#else
    int s = static_cast<int>(h);
    if (::bind(
            s, reinterpret_cast<sockaddr const*>(&storage),
            static_cast<socklen_t>(len)) != 0)
        return false;
    socklen_t name_len = sizeof(storage);
#endif
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&storage), &name_len) != 0)
        return false;
    port_out = v6 ? ntohs(reinterpret_cast<sockaddr_in6*>(&storage)->sin6_port)
                  : ntohs(reinterpret_cast<sockaddr_in*>(&storage)->sin_port);
    return true;
}

// Send a datagram through a descriptor the library no longer owns.
bool
native_send_to_loopback(
    native_handle_type h,
    std::uint16_t port,
    bool v6,
    char const* data,
    std::size_t len)
{
    sockaddr_storage storage{};
    std::size_t addr_len = fill_loopback(storage, port, v6);
#if BOOST_COROSIO_HAS_IOCP
    return ::sendto(
               static_cast<SOCKET>(h), data, static_cast<int>(len), 0,
               reinterpret_cast<sockaddr const*>(&storage),
               static_cast<int>(addr_len)) == static_cast<int>(len);
#else
    return ::sendto(
               static_cast<int>(h), data, len, 0,
               reinterpret_cast<sockaddr const*>(&storage),
               static_cast<socklen_t>(addr_len)) == static_cast<ssize_t>(len);
#endif
}

template<auto Backend>
struct udp_socket_test
{
    void testConstruction()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testOpen()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST(!sock.open());
        BOOST_TEST_EQ(sock.is_open(), true);

        sock.close();
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testOpenV6()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST(!sock.open(family::v6));
        BOOST_TEST_EQ(sock.is_open(), true);

        sock.close();
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testMoveConstruct()
    {
        io_context ioc(Backend);
        udp_socket sock1(ioc);
        BOOST_TEST(!sock1.open());
        BOOST_TEST_EQ(sock1.is_open(), true);

        udp_socket sock2(std::move(sock1));
        BOOST_TEST_EQ(sock1.is_open(), false);
        BOOST_TEST_EQ(sock2.is_open(), true);

        sock2.close();
    }

    void testMoveAssign()
    {
        io_context ioc(Backend);
        udp_socket sock1(ioc);
        udp_socket sock2(ioc);
        BOOST_TEST(!sock1.open());
        BOOST_TEST_EQ(sock1.is_open(), true);
        BOOST_TEST_EQ(sock2.is_open(), false);

        sock2 = std::move(sock1);
        BOOST_TEST_EQ(sock1.is_open(), false);
        BOOST_TEST_EQ(sock2.is_open(), true);

        sock2.close();
    }

    void testBind()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        auto ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});

        // Port should have been assigned
        auto ep = sock.local_endpoint();
        BOOST_TEST_GT(ep.port(), 0);

        sock.close();
    }

    void testBindV6()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v6));

        auto ec = sock.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});

        auto ep = sock.local_endpoint();
        BOOST_TEST_GT(ep.port(), 0);

        sock.close();
    }

    void testBindClosedSocket()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST(
            sock.bind(endpoint(ipv4_address::loopback(), 0)) ==
            std::errc::bad_file_descriptor);
    }

    void testSetOptionClosedFails()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST(
            sock.set_option(socket_option::broadcast(true)) ==
            std::errc::bad_file_descriptor);
    }

    void testGetOptionClosedFails()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        auto [caught, caught_opt] = sock.get_option<socket_option::broadcast>();
        BOOST_TEST(caught == std::errc::bad_file_descriptor);
        BOOST_TEST(!caught_opt.value());
    }

    void testClosedOpsComplete()
    {
        // Datagram operations on a closed socket complete with
        // bad_file_descriptor instead of throwing.
        io_context ioc(Backend);
        udp_socket sock(ioc);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[16];
            char const msg[] = "x";
            endpoint src;

            auto [e1, n1] = co_await sock.send_to(
                capy::const_buffer(msg, sizeof(msg)),
                endpoint(ipv4_address::loopback(), 1));
            BOOST_TEST(e1 == std::errc::bad_file_descriptor);

            auto [e2, n2] = co_await sock.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), src);
            BOOST_TEST(e2 == std::errc::bad_file_descriptor);

            auto [e3, n3] =
                co_await sock.send(capy::const_buffer(msg, sizeof(msg)));
            BOOST_TEST(e3 == std::errc::bad_file_descriptor);

            auto [e4, n4] =
                co_await sock.recv(capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(e4 == std::errc::bad_file_descriptor);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void testBindAddressInUse()
    {
        io_context ioc(Backend);

        udp_socket sock1(ioc);
        BOOST_TEST(!sock1.open());
        auto ec = sock1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto port = sock1.local_endpoint().port();

        udp_socket sock2(ioc);
        BOOST_TEST(!sock2.open());
        ec = sock2.bind(endpoint(ipv4_address::loopback(), port));
        // make_err normalizes WSAEADDRINUSE, so the condition
        // compares portably on every toolchain.
        BOOST_TEST(ec == std::errc::address_in_use);

        sock1.close();
        sock2.close();
    }

    void testClosedAccessorsReturnDefaults()
    {
        // Accessors on a closed socket must not throw and must
        // return sentinel/default values.
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST_EQ(sock.is_open(), false);
        auto const invalid = detail::invalid_native_handle;
        BOOST_TEST_EQ(sock.native_handle(), invalid);
        BOOST_TEST(sock.local_endpoint() == endpoint{});
        BOOST_TEST(sock.remote_endpoint() == endpoint{});

        // cancel() on a closed socket is a no-op (early return).
        sock.cancel();
        BOOST_TEST_EQ(sock.is_open(), false);

        // close() on a closed socket is a no-op (early return).
        sock.close();
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testOpenIdempotent()
    {
        // Re-opening an already-open socket returns without re-creating
        // the underlying handle (early return at the head of open()).
        io_context ioc(Backend);
        udp_socket sock(ioc);

        BOOST_TEST(!sock.open());
        BOOST_TEST(sock.is_open());
        auto nh = sock.native_handle();

        BOOST_TEST(!sock.open());
        BOOST_TEST(sock.is_open());
        BOOST_TEST_EQ(sock.native_handle(), nh);

        sock.close();
    }

    void testBindNonLocalAddress()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        auto ec =
            sock.bind(endpoint(test::must(make_ipv4_address("1.2.3.4")), 0));
        BOOST_TEST(ec);

        sock.close();
    }

    void testSetOption()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        test::must_ok(
            sock.set_option(socket_option::receive_buffer_size(65536)));
        auto opt =
            test::must(sock.get_option<socket_option::receive_buffer_size>());
        // Kernel may double the value
        BOOST_TEST_GE(opt.value(), 65536);

        test::must_ok(sock.set_option(socket_option::broadcast(true)));
        auto bc = test::must(sock.get_option<socket_option::broadcast>());
        BOOST_TEST(bc.value());

        sock.close();
    }

    void testSendRecvLoopback()
    {
        io_context ioc(Backend);

        udp_socket sender(ioc);
        udp_socket receiver(ioc);

        BOOST_TEST(!sender.open());
        BOOST_TEST(!receiver.open());

        auto ec = receiver.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        auto task = [](udp_socket& s, udp_socket& r,
                       endpoint dest) -> capy::task<> {
            // Send a datagram
            char const msg[] = "hello udp";
            auto [ec1, n1] =
                co_await s.send_to(capy::const_buffer(msg, sizeof(msg)), dest);
            BOOST_TEST_EQ(ec1, std::error_code{});
            BOOST_TEST_EQ(n1, sizeof(msg));

            // Receive the datagram
            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await r.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "hello udp"), 0);

            // Source should be the sender (loopback, ephemeral port)
            BOOST_TEST_EQ(source.address().to_v4(), ipv4_address::loopback());
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, receiver, recv_ep));
        ioc.run();
    }

    void testSendRecvV6Loopback()
    {
        io_context ioc(Backend);

        udp_socket sender(ioc);
        udp_socket receiver(ioc);

        BOOST_TEST(!sender.open(family::v6));
        BOOST_TEST(!receiver.open(family::v6));

        auto ec = receiver.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        auto task = [](udp_socket& s, udp_socket& r,
                       endpoint dest) -> capy::task<> {
            char const msg[] = "hello v6";
            auto [ec1, n1] =
                co_await s.send_to(capy::const_buffer(msg, sizeof(msg)), dest);
            BOOST_TEST_EQ(ec1, std::error_code{});
            BOOST_TEST_EQ(n1, sizeof(msg));

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await r.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "hello v6"), 0);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, receiver, recv_ep));
        ioc.run();
    }

    void testEchoLoopback()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!a.open());
        BOOST_TEST(!b.open());

        auto ec1 = a.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec1, std::error_code{});
        auto ec2 = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec2, std::error_code{});
        auto b_ep = b.local_endpoint();

        // Single task: send from a to b, then recv on b
        auto task = [](udp_socket& s, udp_socket& r,
                       endpoint dest) -> capy::task<> {
            char const msg[] = "roundtrip";
            auto [ec, n] =
                co_await s.send_to(capy::const_buffer(msg, sizeof(msg)), dest);
            BOOST_TEST_EQ(ec, std::error_code{});

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await r.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "roundtrip"), 0);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(a, b, b_ep));
        ioc.run();
    }

    void testMultipleDatagrams()
    {
        io_context ioc(Backend);

        udp_socket sender(ioc);
        udp_socket receiver(ioc);

        BOOST_TEST(!sender.open());
        BOOST_TEST(!receiver.open());

        auto ec = receiver.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        auto task = [](udp_socket& s, udp_socket& r,
                       endpoint dest) -> capy::task<> {
            // Send three datagrams
            for (int i = 0; i < 3; ++i)
            {
                char msg[2] = {static_cast<char>('A' + i), '\0'};
                auto [ec, n] =
                    co_await s.send_to(capy::const_buffer(msg, 2), dest);
                BOOST_TEST_EQ(ec, std::error_code{});
                BOOST_TEST_EQ(n, 2u);
            }

            // Receive three datagrams
            for (int i = 0; i < 3; ++i)
            {
                char buf[64] = {};
                endpoint source;
                auto [ec, n] = co_await r.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), source);
                BOOST_TEST_EQ(ec, std::error_code{});
                BOOST_TEST_EQ(n, 2u);
            }
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, receiver, recv_ep));
        ioc.run();
    }

    void testOptionFailureReported()
    {
#if !BOOST_COROSIO_HAS_IOCP
        // WinSock's acceptance of IPv6-level options on AF_INET
        // sockets varies; the rejection only holds on POSIX backends.
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v4));

        auto const set_ec = sock.set_option(socket_option::v6_only(true));
        BOOST_TEST(bool(set_ec));

        auto [get_ec, get_opt] = sock.get_option<socket_option::v6_only>();
        BOOST_TEST(bool(get_ec));
        BOOST_TEST(!get_opt.value());
        sock.close();
#endif
    }

    void testShutdown()
    {
        io_context ioc(Backend);

        // Closed socket reports bad_file_descriptor
        udp_socket closed(ioc);
        BOOST_TEST(
            closed.shutdown(shutdown_send) == std::errc::bad_file_descriptor);

        // Open socket: outcome is platform-dependent for an
        // unconnected datagram socket; only the path is exercised.
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        std::ignore = sock.shutdown(shutdown_send);
        sock.close();
    }

    void testCancelRecv()
    {
        io_context ioc(Backend);

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        auto ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});

        auto task = [&]() -> capy::task<> {
            bool recv_done = false;
            std::error_code recv_ec;

            auto nested = [&sock, &recv_done, &recv_ec]() -> capy::task<> {
                char buf[64];
                endpoint source;
                auto [ec, n] = co_await sock.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), source);
                recv_ec   = ec;
                recv_done = true;
            };
            capy::run_async(ioc.get_executor())(nested());

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
            sock.cancel();

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(recv_done);
            BOOST_TEST(recv_ec == capy::cond::canceled);
        };
        capy::run_async(ioc.get_executor())(task());

        ioc.run();
        sock.close();
    }

    void testCloseWhileRecving()
    {
        io_context ioc(Backend);

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        auto ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});

        auto task = [&]() -> capy::task<> {
            bool recv_done = false;
            std::error_code recv_ec;

            auto nested = [&sock, &recv_done, &recv_ec]() -> capy::task<> {
                char buf[64];
                endpoint source;
                auto [ec, n] = co_await sock.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), source);
                recv_ec   = ec;
                recv_done = true;
            };
            capy::run_async(ioc.get_executor())(nested());

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
            sock.close();

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(recv_done);
            BOOST_TEST(recv_ec == capy::cond::canceled);
        };
        capy::run_async(ioc.get_executor())(task());

        ioc.run();
    }

    void testStopTokenCancellation()
    {
        io_context ioc(Backend);

        // Two sockets for synchronization: the reader signals
        // readiness by sending a datagram to the canceller.
        udp_socket reader(ioc);
        udp_socket signal_sock(ioc);

        BOOST_TEST(!reader.open());
        BOOST_TEST(!signal_sock.open());

        auto ec1 = reader.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec1, std::error_code{});
        auto ec2 = signal_sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec2, std::error_code{});

        auto signal_ep = signal_sock.local_endpoint();

        std::stop_source stop_src;
        bool recv_done    = false;
        bool failsafe_hit = false;
        std::error_code recv_ec;

        // Reader task: signal ready, then block on recv_from
        auto reader_task = [&]() -> capy::task<> {
            char const msg[] = "R";
            std::ignore =
                co_await reader.send_to(capy::const_buffer(msg, 1), signal_ep);

            char buf[64];
            endpoint source;
            auto [ec, n] = co_await reader.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            recv_ec   = ec;
            recv_done = true;
        };

        // Canceller: wait for the ready signal, then request stop
        auto canceller_task = [&]() -> capy::task<> {
            char buf[1];
            endpoint source;
            std::ignore = co_await signal_sock.recv_from(
                capy::mutable_buffer(buf, 1), source);

            stop_src.request_stop();
        };

        auto failsafe_task = [&]() -> capy::task<> {
            auto [ec] =
                co_await corosio::delay(std::chrono::milliseconds(1000));
            if (!ec && !recv_done)
            {
                failsafe_hit = true;
                reader.cancel();
            }
        };

        capy::run_async(
            ioc.get_executor(), stop_src.get_token())(reader_task());
        capy::run_async(ioc.get_executor())(canceller_task());
        capy::run_async(ioc.get_executor())(failsafe_task());

        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(recv_ec == capy::cond::canceled);
        BOOST_TEST(!failsafe_hit);

        reader.close();
        signal_sock.close();
    }

    void testConcurrentSendRecv()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!a.open());
        BOOST_TEST(!b.open());

        auto ec1 = a.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec1, std::error_code{});
        auto ec2 = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec2, std::error_code{});

        auto a_ep = a.local_endpoint();
        auto b_ep = b.local_endpoint();

        // Exercise simultaneous send_to + recv_from on the same socket
        auto task = [&]() -> capy::task<> {
            bool recv_done = false;
            std::error_code recv_ec;
            std::size_t recv_n = 0;

            // Launch recv_from on socket a (blocks until data arrives)
            auto recv_coro = [&]() -> capy::task<> {
                char buf[64];
                endpoint source;
                auto [ec, n] = co_await a.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), source);
                recv_ec   = ec;
                recv_n    = n;
                recv_done = true;
            };
            capy::run_async(ioc.get_executor())(recv_coro());

            // While a is waiting on recv_from, send from a to b
            char const msg1[] = "from-a";
            auto [ec1, n1]    = co_await a.send_to(
                capy::const_buffer(msg1, sizeof(msg1)), b_ep);
            BOOST_TEST_EQ(ec1, std::error_code{});
            BOOST_TEST_EQ(n1, sizeof(msg1));

            // Receive what a sent on b
            char buf2[64] = {};
            endpoint src2;
            auto [ec2, n2] = co_await b.recv_from(
                capy::mutable_buffer(buf2, sizeof(buf2)), src2);
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(std::strcmp(buf2, "from-a"), 0);

            // Now send from b to a to unblock a's recv_from
            char const msg3[] = "to-a";
            auto [ec3, n3]    = co_await b.send_to(
                capy::const_buffer(msg3, sizeof(msg3)), a_ep);
            BOOST_TEST_EQ(ec3, std::error_code{});

            // Wait for recv to complete
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(recv_done);
            BOOST_TEST_EQ(recv_ec, std::error_code{});
            BOOST_TEST_EQ(recv_n, sizeof(msg3));
        };

        capy::run_async(ioc.get_executor())(task());
        ioc.run();

        a.close();
        b.close();
    }

    void testZeroByteDatagram()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Unconnected: 0-byte send_to is transmitted on the wire, and
        // 0-byte recv_from actually dequeues a datagram and captures
        // the sender's endpoint.
        {
            udp_socket sender(ioc), receiver(ioc);
            BOOST_TEST(!sender.open(family::v4));
            BOOST_TEST(!receiver.open(family::v4));
            BOOST_TEST(!sender.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!receiver.bind(endpoint(ipv4_address::loopback(), 0)));

            auto sender_ep   = sender.local_endpoint();
            auto receiver_ep = receiver.local_endpoint();
            endpoint const sentinel(ipv4_address::loopback(), 12345);

            // (a) 0-byte send_to followed by "ok": non-empty recv_from must
            // see the 0-byte datagram first, then "ok".
            std::error_code s1_ec, s2_ec, r1_ec, r2_ec;
            std::size_t s1_n = 99, s2_n = 99, r1_n = 99, r2_n = 99;
            endpoint r1_src = sentinel;
            endpoint r2_src = sentinel;
            char buf[8]     = {};

            auto task_send_check = [&]() -> capy::task<> {
                auto [e1, n1] = co_await sender.send_to(
                    capy::const_buffer(nullptr, 0), receiver_ep);
                s1_ec = e1;
                s1_n  = n1;
                auto [e2, n2] = co_await sender.send_to(
                    capy::const_buffer("ok", 2), receiver_ep);
                s2_ec = e2;
                s2_n  = n2;

                auto [re1, rn1] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), r1_src);
                r1_ec = re1;
                r1_n  = rn1;
                if (re1 || rn1 != 0)
                    co_return;
                auto [re2, rn2] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), r2_src);
                r2_ec = re2;
                r2_n  = rn2;
            };

            capy::run_async(ex)(task_send_check());
            ioc.run();
            ioc.restart();

            BOOST_TEST(!s1_ec);
            BOOST_TEST_EQ(s1_n, 0u);
            BOOST_TEST(!s2_ec);
            BOOST_TEST_EQ(s2_n, 2u);
            BOOST_TEST(!r1_ec);
            BOOST_TEST_EQ(r1_n, 0u);
            BOOST_TEST_EQ(r1_src, sender_ep);
            BOOST_TEST(!r2_ec);
            BOOST_TEST_EQ(r2_n, 2u);
            BOOST_TEST_EQ(r2_src, sender_ep);
            BOOST_TEST(std::memcmp(buf, "ok", 2) == 0);

            // (b) 0-byte recv_from must dequeue the 0-byte datagram and
            // populate source, leaving the next datagram ("hi") for the
            // following recv_from.
            endpoint r3_src = sentinel;
            endpoint r4_src = sentinel;
            std::error_code r3_ec, r4_ec;
            std::size_t r3_n = 99, r4_n = 99;
            char buf2[8] = {};

            auto task_recv_empty = [&]() -> capy::task<> {
                std::ignore = co_await sender.send_to(
                    capy::const_buffer(nullptr, 0), receiver_ep);
                std::ignore = co_await sender.send_to(
                    capy::const_buffer("hi", 2), receiver_ep);

                auto [re3, rn3] = co_await receiver.recv_from(
                    capy::mutable_buffer(nullptr, 0), r3_src);
                r3_ec = re3;
                r3_n  = rn3;
                auto [re4, rn4] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf2, sizeof(buf2)), r4_src);
                r4_ec = re4;
                r4_n  = rn4;
            };

            capy::run_async(ex)(task_recv_empty());
            ioc.run();
            ioc.restart();

            BOOST_TEST(!r3_ec);
            BOOST_TEST_EQ(r3_n, 0u);
            BOOST_TEST_EQ(r3_src, sender_ep);
            BOOST_TEST(!r4_ec);
            BOOST_TEST_EQ(r4_n, 2u);
            BOOST_TEST_EQ(r4_src, sender_ep);
            BOOST_TEST(std::memcmp(buf2, "hi", 2) == 0);
        }

        // Connected: 0-byte send is transmitted, and 0-byte recv dequeues it.
        {
            udp_socket s1(ioc), s2(ioc);
            BOOST_TEST(!s1.open(family::v4));
            BOOST_TEST(!s2.open(family::v4));
            BOOST_TEST(!s1.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!s2.bind(endpoint(ipv4_address::loopback(), 0)));

            std::error_code c1_ec, c2_ec, r1_ec, r2_ec, r3_ec, r4_ec;
            std::size_t r1_n = 99, r2_n = 99, r3_n = 99, r4_n = 99;
            char buf1[8] = {};
            char buf2[8] = {};

            auto task_conn = [&]() -> capy::task<> {
                auto [ce1] = co_await s1.connect(s2.local_endpoint());
                c1_ec      = ce1;
                auto [ce2] = co_await s2.connect(s1.local_endpoint());
                c2_ec      = ce2;

                // 0-byte send followed by "ab", read with non-empty recv
                std::ignore = co_await s1.send(capy::const_buffer(nullptr, 0));
                std::ignore = co_await s1.send(capy::const_buffer("ab", 2));

                auto [e1, n1] =
                    co_await s2.recv(capy::mutable_buffer(buf1, sizeof(buf1)));
                r1_ec = e1;
                r1_n  = n1;
                if (e1 || n1 != 0)
                    co_return;
                auto [e2, n2] =
                    co_await s2.recv(capy::mutable_buffer(buf1, sizeof(buf1)));
                r2_ec = e2;
                r2_n  = n2;

                // 0-byte send followed by "cd", dequeue first with 0-byte recv
                std::ignore = co_await s1.send(capy::const_buffer(nullptr, 0));
                std::ignore = co_await s1.send(capy::const_buffer("cd", 2));

                auto [e3, n3] = co_await s2.recv(capy::mutable_buffer(nullptr, 0));
                r3_ec         = e3;
                r3_n          = n3;
                auto [e4, n4] =
                    co_await s2.recv(capy::mutable_buffer(buf2, sizeof(buf2)));
                r4_ec = e4;
                r4_n  = n4;
            };

            capy::run_async(ex)(task_conn());
            ioc.run();

            BOOST_TEST(!c1_ec);
            BOOST_TEST(!c2_ec);
            BOOST_TEST(!r1_ec);
            BOOST_TEST_EQ(r1_n, 0u);
            BOOST_TEST(!r2_ec);
            BOOST_TEST_EQ(r2_n, 2u);
            BOOST_TEST(std::memcmp(buf1, "ab", 2) == 0);
            BOOST_TEST(!r3_ec);
            BOOST_TEST_EQ(r3_n, 0u);
            BOOST_TEST(!r4_ec);
            BOOST_TEST_EQ(r4_n, 2u);
            BOOST_TEST(std::memcmp(buf2, "cd", 2) == 0);
        }
    }

    void testEmptyBufferRecv()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket receiver(ioc), sender(ioc);
        BOOST_TEST(!receiver.open(family::v4));
        BOOST_TEST(!sender.open(family::v4));
        BOOST_TEST(!receiver.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!sender.bind(endpoint(ipv4_address::loopback(), 0)));

        endpoint source;
        std::error_code rec;
        std::size_t rn = 99;
        bool recv_done = false;
        bool send_done = false;

        auto recv_task = [&]() -> capy::task<> {
            auto [ec, n] = co_await receiver.recv_from(
                capy::mutable_buffer(nullptr, 0), source);
            rec       = ec;
            rn        = n;
            recv_done = true;
        };

        auto send_task = [&]() -> capy::task<> {
            // recv_from must still be waiting until a datagram is sent
            BOOST_TEST(!recv_done);
            [[maybe_unused]] auto [ec, n] = co_await sender.send_to(
                capy::const_buffer(nullptr, 0), receiver.local_endpoint());
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 0u);
            send_done = true;
        };

        capy::run_async(ex)(recv_task());
        capy::run_async(ex)(send_task());
        ioc.run();

        BOOST_TEST(send_done);
        BOOST_TEST(recv_done);
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 0u);
        BOOST_TEST_EQ(source, sender.local_endpoint());
        receiver.close();
        sender.close();
    }

    void testEmptyBufferSend()
    {
        io_context ioc(Backend);

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        auto ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});

        auto task = [&]() -> capy::task<> {
            auto [ec, n] = co_await sock.send_to(
                capy::const_buffer(nullptr, 0),
                endpoint(ipv4_address::loopback(), 9));
            BOOST_TEST_EQ(n, 0u);
        };

        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        sock.close();
    }

    void testMulticastLoopHops()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        test::must_ok(sock.set_option(socket_option::multicast_loop(true)));
        auto loop =
            test::must(sock.get_option<socket_option::multicast_loop>());
        BOOST_TEST(loop.value());

        test::must_ok(sock.set_option(socket_option::multicast_loop(false)));
        loop = test::must(sock.get_option<socket_option::multicast_loop>());
        BOOST_TEST(!loop.value());

        test::must_ok(sock.set_option(socket_option::multicast_hops(4)));
        auto hops =
            test::must(sock.get_option<socket_option::multicast_hops>());
        BOOST_TEST_EQ(hops.value(), 4);

        sock.close();
    }

    void testMulticastLoopHopsV6()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v6));

        test::must_ok(sock.set_option(socket_option::multicast_loop(true)));
        auto loop =
            test::must(sock.get_option<socket_option::multicast_loop>());
        BOOST_TEST(loop.value());

        test::must_ok(sock.set_option(socket_option::multicast_loop(false)));
        loop = test::must(sock.get_option<socket_option::multicast_loop>());
        BOOST_TEST(!loop.value());

        test::must_ok(sock.set_option(socket_option::multicast_hops(4)));
        auto hops =
            test::must(sock.get_option<socket_option::multicast_hops>());
        BOOST_TEST_EQ(hops.value(), 4);

        sock.close();
    }

    void testConnect()
    {
        io_context ioc(Backend);

        udp_socket sender(ioc);
        udp_socket receiver(ioc);

        BOOST_TEST(!receiver.open());
        auto ec = receiver.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        BOOST_TEST(!sender.open());

        auto task = [](udp_socket& s, endpoint dest) -> capy::task<> {
            auto [ec] = co_await s.connect(dest);
            BOOST_TEST_EQ(ec, std::error_code{});
            BOOST_TEST_EQ(s.remote_endpoint().port(), dest.port());
            BOOST_TEST_EQ(
                s.remote_endpoint().address().to_v4(), dest.address().to_v4());
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, recv_ep));
        ioc.run();
    }

    void testConnectAutoOpen()
    {
        io_context ioc(Backend);

        udp_socket receiver(ioc);
        BOOST_TEST(!receiver.open());
        auto ec = receiver.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        udp_socket sender(ioc);
        BOOST_TEST_EQ(sender.is_open(), false);

        auto task = [](udp_socket& s, endpoint dest) -> capy::task<> {
            auto [ec] = co_await s.connect(dest);
            BOOST_TEST_EQ(ec, std::error_code{});
            BOOST_TEST_EQ(s.is_open(), true);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, recv_ep));
        ioc.run();
    }

    void testSendRecvConnected()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!b.open());
        auto ec = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto b_ep = b.local_endpoint();

        auto task = [](udp_socket& a, udp_socket& b,
                       endpoint dest) -> capy::task<> {
            // Connect a -> b
            auto [ec1] = co_await a.connect(dest);
            BOOST_TEST_EQ(ec1, std::error_code{});

            // Send via connected send
            char const msg[] = "connected";
            auto [ec2, n2] =
                co_await a.send(capy::const_buffer(msg, sizeof(msg)));
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));

            // Receive on b (still connectionless)
            char buf[64] = {};
            endpoint source;
            auto [ec3, n3] = co_await b.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec3, std::error_code{});
            BOOST_TEST_EQ(n3, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "connected"), 0);

            // Connect b -> a so we can use connected recv
            auto [ec4] = co_await b.connect(source);
            BOOST_TEST_EQ(ec4, std::error_code{});

            // Send from b, receive on a via connected recv
            char const reply[] = "reply";
            auto [ec5, n5] =
                co_await b.send(capy::const_buffer(reply, sizeof(reply)));
            BOOST_TEST_EQ(ec5, std::error_code{});

            char buf2[64] = {};
            auto [ec6, n6] =
                co_await a.recv(capy::mutable_buffer(buf2, sizeof(buf2)));
            BOOST_TEST_EQ(ec6, std::error_code{});
            BOOST_TEST_EQ(n6, sizeof(reply));
            BOOST_TEST_EQ(std::strcmp(buf2, "reply"), 0);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(a, b, b_ep));
        ioc.run();
    }

    // message_flags::peek must map to the native peek flag on every
    // backend; a raw pass-through of the portable value selects the
    // wrong native flag.
    void testRecvPeek()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!b.open());
        auto ec = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto b_ep = b.local_endpoint();

        bool done = false;
        auto task = [](udp_socket& a, udp_socket& b, endpoint dest,
                       bool& d) -> capy::task<> {
            auto [ec1] = co_await a.connect(dest);
            BOOST_TEST_EQ(ec1, std::error_code{});
            auto [ec2] = co_await b.connect(a.local_endpoint());
            BOOST_TEST_EQ(ec2, std::error_code{});

            char const msg[] = "peek test";
            auto [se, sn] =
                co_await a.send(capy::const_buffer(msg, sizeof(msg)));
            BOOST_TEST_EQ(se, std::error_code{});
            BOOST_TEST_EQ(sn, sizeof(msg));

            // Peek -- should not consume
            char buf1[64]   = {};
            auto [re1, rn1] = co_await b.recv(
                capy::mutable_buffer(buf1, sizeof(buf1)), message_flags::peek);
            BOOST_TEST_EQ(re1, std::error_code{});
            BOOST_TEST_EQ(rn1, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf1, "peek test"), 0);

            // Normal recv -- should get the same datagram
            char buf2[64] = {};
            auto [re2, rn2] =
                co_await b.recv(capy::mutable_buffer(buf2, sizeof(buf2)));
            BOOST_TEST_EQ(re2, std::error_code{});
            BOOST_TEST_EQ(rn2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf2, "peek test"), 0);
            d = true;
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(a, b, b_ep, done));
        ioc.run();
        BOOST_TEST(done);
    }

    void testRecvFromPeek()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!a.open());
        BOOST_TEST(!b.open());
        auto eca = a.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(eca, std::error_code{});
        auto ecb = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ecb, std::error_code{});
        auto a_port = a.local_endpoint().port();
        auto b_ep   = b.local_endpoint();

        bool done = false;
        auto task = [](udp_socket& a, udp_socket& b, endpoint dest,
                       std::uint16_t sender_port, bool& d) -> capy::task<> {
            char const msg[] = "recv_from peek";
            auto [se, sn] =
                co_await a.send_to(capy::const_buffer(msg, sizeof(msg)), dest);
            BOOST_TEST_EQ(se, std::error_code{});
            BOOST_TEST_EQ(sn, sizeof(msg));

            // Peek via recv_from -- should not consume
            char buf1[64] = {};
            endpoint src1;
            auto [re1, rn1] = co_await b.recv_from(
                capy::mutable_buffer(buf1, sizeof(buf1)), src1,
                message_flags::peek);
            BOOST_TEST_EQ(re1, std::error_code{});
            BOOST_TEST_EQ(rn1, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf1, "recv_from peek"), 0);
            BOOST_TEST_EQ(src1.port(), sender_port);

            // Normal recv_from -- should get the same datagram
            char buf2[64] = {};
            endpoint src2;
            auto [re2, rn2] = co_await b.recv_from(
                capy::mutable_buffer(buf2, sizeof(buf2)), src2);
            BOOST_TEST_EQ(re2, std::error_code{});
            BOOST_TEST_EQ(rn2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf2, "recv_from peek"), 0);
            BOOST_TEST_EQ(src2.port(), sender_port);
            d = true;
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(a, b, b_ep, a_port, done));
        ioc.run();
        BOOST_TEST(done);
    }

    void testSendRecvConnectedV6()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!b.open(family::v6));
        auto ec = b.bind(endpoint(ipv6_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto b_ep = b.local_endpoint();

        auto task = [](udp_socket& a, udp_socket& b,
                       endpoint dest) -> capy::task<> {
            auto [ec1] = co_await a.connect(dest);
            BOOST_TEST_EQ(ec1, std::error_code{});

            char const msg[] = "v6conn";
            auto [ec2, n2] =
                co_await a.send(capy::const_buffer(msg, sizeof(msg)));
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));

            char buf[64] = {};
            endpoint source;
            auto [ec3, n3] = co_await b.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec3, std::error_code{});
            BOOST_TEST_EQ(n3, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "v6conn"), 0);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(a, b, b_ep));
        ioc.run();
    }

    void testCancelConnectedRecv()
    {
        io_context ioc(Backend);

        udp_socket a(ioc);
        udp_socket b(ioc);

        BOOST_TEST(!b.open());
        auto ec = b.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto b_ep = b.local_endpoint();

        auto task = [&]() -> capy::task<> {
            auto [ec1] = co_await a.connect(b_ep);
            BOOST_TEST_EQ(ec1, std::error_code{});

            bool recv_done = false;
            std::error_code recv_ec;

            auto nested = [&a, &recv_done, &recv_ec]() -> capy::task<> {
                char buf[64];
                auto [ec, n] =
                    co_await a.recv(capy::mutable_buffer(buf, sizeof(buf)));
                recv_ec   = ec;
                recv_done = true;
            };
            capy::run_async(ioc.get_executor())(nested());

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));
            a.cancel();

            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(50));

            BOOST_TEST(recv_done);
            BOOST_TEST(recv_ec == capy::cond::canceled);
        };
        capy::run_async(ioc.get_executor())(task());

        ioc.run();
    }

    void testMulticastJoinV4()
    {
        io_context ioc(Backend);

        udp_socket receiver(ioc);
        udp_socket sender(ioc);

        BOOST_TEST(!receiver.open());
        BOOST_TEST(!sender.open());

        auto ec = receiver.bind(endpoint(ipv4_address::any(), 0));
        BOOST_TEST_EQ(ec, std::error_code{});
        auto recv_ep = receiver.local_endpoint();

        // Join may fail with an environment-specific error in CI
        // without multicast routing; skip the rest of the test.
        if (receiver.set_option(
                socket_option::join_group(
                    test::must(make_ipv4_address("239.255.0.1")))))
        {
            receiver.close();
            sender.close();
            return;
        }

        test::must_ok(receiver.set_option(socket_option::multicast_loop(true)));

        auto task = [](udp_socket& s, udp_socket& r,
                       unsigned short port) -> capy::task<> {
            endpoint dest(test::must(make_ipv4_address("239.255.0.1")), port);
            char const msg[] = "mcast";
            auto [ec1, n1] =
                co_await s.send_to(capy::const_buffer(msg, sizeof(msg)), dest);
            // CI runners may lack a multicast route (EHOSTUNREACH)
            if (ec1)
                co_return;

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await r.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST_EQ(ec2, std::error_code{});
            BOOST_TEST_EQ(n2, sizeof(msg));
            BOOST_TEST_EQ(std::strcmp(buf, "mcast"), 0);
        };

        auto ex = ioc.get_executor();
        capy::run_async(ex)(task(sender, receiver, recv_ep.port()));
        ioc.run();

        receiver.close();
        sender.close();
    }

    // Multicast set_option tests below accept any error code.
    // Multicast routing is environment-specific: we've observed at
    // least EADDRNOTAVAIL (Linux containers), EINVAL (BSD strict
    // RFC 3493 reading), and ENODEV (interface-scoped without scope id)
    // across CI runs. The library code path is exercised either way;
    // these tests are for coverage of set_option, not for asserting
    // that the kernel completes the request.

    void testMulticastLeaveV4()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        if (!sock.set_option(
                socket_option::join_group(
                    test::must(make_ipv4_address("239.255.0.2")))))
        {
            std::ignore = sock.set_option(
                socket_option::leave_group(
                    test::must(make_ipv4_address("239.255.0.2"))));
        }
        BOOST_TEST_PASS();

        sock.close();
    }

    void testMulticastJoinLeaveV6()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v6));

        if (!sock.set_option(
                socket_option::join_group(
                    test::must(make_ipv6_address("ff02::1")))))
        {
            std::ignore = sock.set_option(
                socket_option::leave_group(
                    test::must(make_ipv6_address("ff02::1"))));
        }
        BOOST_TEST_PASS();

        sock.close();
    }

    void testMulticastInterfaceV4()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        std::ignore = sock.set_option(
            socket_option::multicast_interface(ipv4_address::any()));
        BOOST_TEST_PASS();

        sock.close();
    }

    void testMulticastInterfaceV6()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v6));

        if (!sock.set_option(socket_option::multicast_interface(0)))
        {
            auto [ec, opt] =
                sock.get_option<socket_option::multicast_interface>();
            if (!ec)
                BOOST_TEST_EQ(opt.if_index(), 0u);
        }
        BOOST_TEST_PASS();

        sock.close();
    }

    void testBufferSizeBoundary()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        // Linux clamps SO_RCVBUF=0 to a minimum and reports success;
        // BSD platforms (macOS, FreeBSD) reject 0 with EINVAL.
        if (!sock.set_option(socket_option::receive_buffer_size(0)))
        {
            // Linux clamps to a minimum > 0; Windows allows 0.
            auto [ec, opt] =
                sock.get_option<socket_option::receive_buffer_size>();
            BOOST_TEST(!ec);
            BOOST_TEST(opt.value() >= 0);
        }

        if (!sock.set_option(socket_option::send_buffer_size(0)))
        {
            // Linux clamps to a minimum > 0; Windows allows 0.
            auto [ec, opt] = sock.get_option<socket_option::send_buffer_size>();
            BOOST_TEST(!ec);
            BOOST_TEST(opt.value() >= 0);
        }

        // Large value: set succeeds on every platform, but the kernel
        // may clamp to net.core.rmem_max (often a few hundred KiB in
        // constrained containers). Only assert non-zero.
        test::must_ok(
            sock.set_option(socket_option::receive_buffer_size(1024 * 1024)));
        int rcv =
            test::must(sock.get_option<socket_option::receive_buffer_size>())
                .value();
        BOOST_TEST(rcv > 0);

        sock.close();
    }

    void testWrongProtocolNoDelayOnUdp()
    {
        // TCP_NODELAY is meaningful only on TCP; setting on UDP must error.
        io_context ioc(Backend);
        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        BOOST_TEST(bool(sock.set_option(socket_option::no_delay(true))));

        sock.close();
    }

    // Adopt a natively created bound datagram socket and round-trip a
    // datagram through the library in both directions.
    void testAssignBoundSocket()
    {
        io_context ioc(Backend);

        udp_socket peer(ioc);
        BOOST_TEST(!peer.open());
        auto ec = peer.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto peer_ep = peer.local_endpoint();

        auto nfd = make_native_socket(AF_INET, SOCK_DGRAM);
        BOOST_TEST(nfd != invalid_native_socket);
        std::uint16_t nport = 0;
        BOOST_TEST(native_bind_loopback(nfd, false, nport));
        make_native_adoptable(nfd);

        udp_socket adopted(ioc);
        BOOST_TEST(!adopted.assign(nfd));
        BOOST_TEST(adopted.is_open());
        BOOST_TEST(adopted.native_handle() == nfd);
        BOOST_TEST_EQ(adopted.local_endpoint().port(), nport);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char const msg[] = "adopted";
            auto [ec1, n1]   = co_await adopted.send_to(
                capy::const_buffer(msg, sizeof(msg)), peer_ep);
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(n1, sizeof(msg));

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await peer.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(n2, sizeof(msg));
            BOOST_TEST_EQ(source.port(), nport);

            // Reverse direction through the adopted socket.
            char const reply[]              = "back";
            [[maybe_unused]] auto [ec3, n3] = co_await peer.send_to(
                capy::const_buffer(reply, sizeof(reply)), source);
            BOOST_TEST(!ec3);

            char buf2[64] = {};
            endpoint from;
            auto [ec4, n4] = co_await adopted.recv_from(
                capy::mutable_buffer(buf2, sizeof(buf2)), from);
            BOOST_TEST(!ec4);
            BOOST_TEST_EQ(n4, sizeof(reply));
            done = (std::strcmp(buf2, "back") == 0);
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    // Rejection matrix: bad handle, wrong type, wrong family, self.
    void testAssignRejections()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        auto expect_error = [&](native_handle_type h) {
            BOOST_TEST(sock.assign(h));
        };

#if BOOST_COROSIO_HAS_IOCP
        BOOST_TEST(
            sock.assign(invalid_native_socket) == std::errc::not_a_socket);
#else
        BOOST_TEST(
            sock.assign(invalid_native_socket) ==
            std::errc::bad_file_descriptor);
#endif

        expect_error(invalid_native_socket);
        BOOST_TEST(!sock.is_open());

        auto st = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(st != invalid_native_socket);
        {
            // The rejection code is part of the portable contract.
            BOOST_TEST(sock.assign(st) == std::errc::wrong_protocol_type);
        }
        BOOST_TEST(native_socket_valid(st)); // caller keeps it
        close_native_socket(st);

#if BOOST_COROSIO_POSIX
        auto un = make_native_socket(AF_UNIX, SOCK_DGRAM);
        BOOST_TEST(un != invalid_native_socket);
        expect_error(un);
        BOOST_TEST(native_socket_valid(un));
        close_native_socket(un);
#endif

        BOOST_TEST(!sock.open(family::v4));
        expect_error(sock.native_handle());
        BOOST_TEST(sock.is_open());
        sock.close();
    }

    // A failed assign over an open socket leaves it functional.
    void testAssignFailureKeepsSocket()
    {
        io_context ioc(Backend);

        udp_socket peer(ioc);
        BOOST_TEST(!peer.open());
        auto ec = peer.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto peer_ep = peer.local_endpoint();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto before = sock.native_handle();

        auto st = make_native_socket(AF_INET, SOCK_STREAM);
        BOOST_TEST(st != invalid_native_socket);
        BOOST_TEST(sock.assign(st));
        BOOST_TEST(native_socket_valid(st));
        close_native_socket(st);

        BOOST_TEST(sock.is_open());
        BOOST_TEST(sock.native_handle() == before);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char const msg[] = "intact";
            auto [ec1, n1]   = co_await sock.send_to(
                capy::const_buffer(msg, sizeof(msg)), peer_ep);
            BOOST_TEST(!ec1);

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await peer.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST(!ec2);
            done = (n2 == n1);
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    // assign() over an open socket is refused and leaves its pending
    // operations undisturbed.
    void testAssignOverOpenKeepsPending()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket peer(ioc);
        BOOST_TEST(!peer.open());
        auto ec = peer.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto sock_ep = sock.local_endpoint();
        auto held    = sock.native_handle();

        auto nfd = make_native_socket(AF_INET, SOCK_DGRAM);
        BOOST_TEST(nfd != invalid_native_socket);
        make_native_adoptable(nfd);

        std::error_code recv_ec;
        std::size_t recv_n = 0;
        bool recv_done     = false;
        char buf[64];
        endpoint source;

        auto receiver = [&]() -> capy::task<> {
            auto [rec, rn] = co_await sock.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            recv_ec   = rec;
            recv_n    = rn;
            recv_done = true;
        };
        auto adopter = [&]() -> capy::task<> {
            BOOST_TEST(sock.assign(nfd) == error::already_open);
            BOOST_TEST_EQ(recv_done, false);
            BOOST_TEST(sock.native_handle() == held);
            char const msg[]                = "after";
            [[maybe_unused]] auto [ec1, n1] = co_await peer.send_to(
                capy::const_buffer(msg, sizeof(msg)), sock_ep);
            BOOST_TEST(!ec1);
        };

        // run_async runs inline to the first suspend, so spawning the
        // receiver first is what guarantees the recv is parked when
        // assign() runs.
        capy::run_async(ex)(receiver());
        capy::run_async(ex)(adopter());
        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(!recv_ec);
        BOOST_TEST_EQ(recv_n, sizeof("after"));
        close_native_socket(nfd);
    }

    // release() hands ownership to the caller only after pending
    // operations have been cancelled, and the descriptor is still
    // bound to its port.
    void testRelease()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket peer(ioc);
        BOOST_TEST(!peer.open());
        auto ec = peer.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto peer_port = peer.local_endpoint().port();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open());
        ec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
        auto sock_port = sock.local_endpoint().port();

        std::error_code recv_ec;
        bool recv_done = false;
        char buf[64];
        endpoint source;
        auto released = invalid_native_socket;

        auto receiver = [&]() -> capy::task<> {
            [[maybe_unused]] auto [rec, rn] = co_await sock.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            recv_ec   = rec;
            recv_done = true;
        };
        auto releaser = [&]() -> capy::task<> {
            auto [rel_ec, rel_h] = sock.release();
            BOOST_TEST(!rel_ec);
            released = rel_h;
            co_return;
        };

        capy::run_async(ex)(receiver());
        capy::run_async(ex)(releaser());
        ioc.run();
        ioc.restart();

        BOOST_TEST(recv_done);
        BOOST_TEST(recv_ec == capy::cond::canceled);
        BOOST_TEST(!sock.is_open());
        BOOST_TEST(released != invalid_native_socket);

        char const msg[] = "released";
        BOOST_TEST(native_send_to_loopback(
            released, peer_port, false, msg, sizeof(msg)));

        bool got    = false;
        auto peeker = [&]() -> capy::task<> {
            char in[64] = {};
            endpoint from;
            auto [rec, rn] = co_await peer.recv_from(
                capy::mutable_buffer(in, sizeof(in)), from);
            BOOST_TEST(!rec);
            got = (rn == sizeof(msg) && from.port() == sock_port);
        };
        capy::run_async(ex)(peeker());
        ioc.run();
        BOOST_TEST(got);

        close_native_socket(released);
    }

    void testReleaseClosedFails()
    {
        io_context ioc(Backend);
        udp_socket sock(ioc);

        auto [ec, h] = sock.release();
        BOOST_TEST(ec == std::errc::bad_file_descriptor);
        BOOST_TEST(h == detail::invalid_native_handle);
    }

    // v6 adoption: the cached endpoint must report v6.
    void testAssignV6()
    {
        io_context ioc(Backend);

        udp_socket peer(ioc);
        BOOST_TEST(!peer.open(family::v6));
        auto ec = peer.bind(endpoint(ipv6_address::loopback(), 0));
        if (ec)
            return; // no IPv6 loopback on this host
        auto peer_ep = peer.local_endpoint();

        auto nfd = make_native_socket(AF_INET6, SOCK_DGRAM);
        if (nfd == invalid_native_socket)
            return;
        std::uint16_t nport = 0;
        if (!native_bind_loopback(nfd, true, nport))
        {
            close_native_socket(nfd);
            return;
        }
        make_native_adoptable(nfd);

        udp_socket adopted(ioc);
        BOOST_TEST(!adopted.assign(nfd));
        BOOST_TEST(adopted.is_open());
        BOOST_TEST(adopted.local_endpoint().is_v6());
        BOOST_TEST_EQ(adopted.local_endpoint().port(), nport);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char const msg[] = "v6adopt";
            auto [ec1, n1]   = co_await adopted.send_to(
                capy::const_buffer(msg, sizeof(msg)), peer_ep);
            BOOST_TEST(!ec1);

            char buf[64] = {};
            endpoint source;
            auto [ec2, n2] = co_await peer.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            BOOST_TEST(!ec2);
            BOOST_TEST(source.is_v6());
            done = (n2 == n1);
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    // Destroy the io_context with datagram completions already queued.
    // Both receives are parked before either datagram is sent, so the
    // one handler the loop dispatches leaves the rest of that batch
    // for the scheduler's shutdown to drain.
    void testDestroyWithQueuedDatagrams()
    {
        int resumed        = 0;
        int before_destroy = 0;
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();
            udp_socket r1(ioc), r2(ioc), s1(ioc), s2(ioc);
            BOOST_TEST(!r1.open());
            BOOST_TEST(!r2.open());
            BOOST_TEST(!s1.open());
            BOOST_TEST(!s2.open());
            BOOST_TEST(!r1.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!r2.bind(endpoint(ipv4_address::loopback(), 0)));

            auto const ep1 = r1.local_endpoint();
            auto const ep2 = r2.local_endpoint();

            char b1[8], b2[8];
            endpoint from1, from2;
            auto reader = [&](udp_socket& s, char* p,
                              endpoint& from) -> capy::task<> {
                std::ignore =
                    co_await s.recv_from(capy::mutable_buffer(p, 8), from);
                ++resumed;
            };
            auto writer = [&](udp_socket& s, endpoint dest) -> capy::task<> {
                std::ignore =
                    co_await s.send_to(capy::const_buffer("x", 1), dest);
                ++resumed;
            };
            capy::run_async(ex)(reader(r1, b1, from1));
            capy::run_async(ex)(reader(r2, b2, from2));
            capy::run_async(ex)(writer(s1, ep1));
            capy::run_async(ex)(writer(s2, ep2));
            // Four handlers start the four coroutines; the fifth
            // delivers one completion out of the batch they produce.
            for (int i = 0; i < 5; ++i)
                std::ignore = ioc.run_one();
            before_destroy = resumed;
        }
        BOOST_TEST_EQ(resumed, before_destroy);
    }

    void testRecvReportsIcmpRefusal()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket probe(ioc), s(ioc);
        BOOST_TEST(!probe.open(family::v4));
        BOOST_TEST(!probe.bind(endpoint(ipv4_address::loopback(), 0)));
        auto dead = probe.local_endpoint();

        // Bound while the probe still holds `dead`, so connect() can't
        // pick the freed port and leave `s` talking to itself.
        BOOST_TEST(!s.open(family::v4));
        BOOST_TEST(!s.bind(endpoint(ipv4_address::loopback(), 0)));
        probe.close();

        std::error_code cec, sec;
        auto setup = [&]() -> capy::task<> {
            auto [c]    = co_await s.connect(dead);
            cec         = c;
            auto [e, n] = co_await s.send(capy::const_buffer("x", 1));
            std::ignore = n;
            sec         = e;
        };
        capy::run_async(ex)(setup());
        ioc.run();
        ioc.restart();
        BOOST_TEST(!cec);

        // Loopback usually queues the port-unreachable error before
        // the recv initiates, but no interleaving is guaranteed: a
        // platform may wake the recv without the error on the first
        // readiness, so benign empty completions are retried, and a
        // failsafe cancel bounds the wait where the error never
        // surfaces. Data can never legitimately arrive: nothing sends
        // to this socket.
        char buf[8];
        std::error_code rec;
        std::size_t stray_bytes = 0;
        std::stop_source done;
        auto receiver = [&]() -> capy::task<> {
            for (int i = 0; i < 8; ++i)
            {
                auto [ec, n] =
                    co_await s.recv(capy::mutable_buffer(buf, sizeof(buf)));
                if (ec)
                {
                    rec = ec;
                    break;
                }
                stray_bytes += n;
            }
            done.request_stop();
        };
        auto failsafe = [&]() -> capy::task<> {
            auto [dec] = co_await corosio::delay(failsafe_timeout);
            if (!dec)
                s.cancel();
        };
        capy::run_async(ex)(receiver());
        capy::run_async(ex, done.get_token())(failsafe());
        ioc.run();
        BOOST_TEST(!!rec);
        BOOST_TEST_EQ(stray_bytes, 0u);
    }

    void testConnectedShutdownSendSucceeds()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket s1(ioc), s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        BOOST_TEST(!s1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!s2.bind(endpoint(ipv4_address::loopback(), 0)));

        bool ok   = false;
        auto task = [&]() -> capy::task<> {
            auto [cec] = co_await s1.connect(s2.local_endpoint());
            if (!cec && !s1.shutdown(shutdown_send))
                ok = true;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(ok);
    }

    void testWaitWriteReady()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket s(ioc);
        BOOST_TEST(!s.open(family::v4));
        BOOST_TEST(!s.bind(endpoint(ipv4_address::loopback(), 0)));

        std::error_code wec = std::make_error_code(std::errc::io_error);
        auto task           = [&]() -> capy::task<> {
            auto [ec] = co_await s.wait(wait_type::write);
            wec       = ec;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(!wec);
    }

    // A datagram larger than the receive buffer completes its receive
    // exactly once, whatever the platform reports about the truncation,
    // and leaves the next receive to the next datagram.
    void testReceiveIntoSmallBufferCompletesOnce()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket s1(ioc), s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        BOOST_TEST(!s1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!s2.bind(endpoint(ipv4_address::loopback(), 0)));

        int first_done = 0;
        std::size_t second_n = 0;
        std::error_code second_ec;
        char second_buf[8] = {};
        auto receiver = [&]() -> capy::task<> {
            char small[8];
            endpoint from;
            auto [e1, n1] = co_await s2.recv_from(
                capy::mutable_buffer(small, sizeof(small)), from);
            std::ignore = e1;
            std::ignore = n1;
            ++first_done;
            auto [e2, n2] = co_await s2.recv_from(
                capy::mutable_buffer(second_buf, sizeof(second_buf)), from);
            second_ec = e2;
            second_n  = n2;
        };
        auto sender = [&]() -> capy::task<> {
            std::vector<char> big(64, 'x');
            std::ignore = co_await s1.send_to(
                capy::const_buffer(big.data(), big.size()),
                s2.local_endpoint());
            std::ignore = co_await s1.send_to(
                capy::const_buffer("ok", 2), s2.local_endpoint());
        };
        capy::run_async(ex)(receiver());
        capy::run_async(ex)(sender());
        ioc.run();
        BOOST_TEST_EQ(first_done, 1);
        BOOST_TEST(!second_ec);
        BOOST_TEST_EQ(second_n, 2u);
        BOOST_TEST(std::memcmp(second_buf, "ok", 2) == 0);
    }

    void testOversizedSendReportsError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket s1(ioc), s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        BOOST_TEST(!s1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!s2.bind(endpoint(ipv4_address::loopback(), 0)));

        // Larger than any UDP datagram can be.
        std::vector<char> big(70000, 'x');
        std::error_code sec;
        auto task = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.send_to(
                capy::const_buffer(big.data(), big.size()),
                s2.local_endpoint());
            std::ignore = n;
            sec         = ec;
        };
        capy::run_async(ex)(task());
        ioc.run();
#if BOOST_COROSIO_POSIX
        BOOST_TEST(sec == std::errc::message_size);
#else
        // Which WSA codes a toolchain's system_category maps to errc
        // conditions differs between MSVC and MinGW.
        BOOST_TEST(!!sec);
#endif
    }

    void testAssignConnectedFdCachesRemote()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        udp_socket s1(ioc), s2(ioc), s3(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        BOOST_TEST(!s1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!s2.bind(endpoint(ipv4_address::loopback(), 0)));
        auto target = s1.local_endpoint();

        bool ok   = false;
        auto task = [&]() -> capy::task<> {
            auto [cec] = co_await s2.connect(target);
            if (cec)
                co_return;
            auto [rel_ec, fd] = s2.release();
            BOOST_TEST(!rel_ec);
            if (!s3.assign(fd) && s3.remote_endpoint() == target)
                ok = true;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(ok);
    }

    void testAssignOnOpenIsAlreadyOpen()
    {
        io_context ioc(Backend);
        udp_socket obj(ioc);
        BOOST_TEST(!obj.open(family::v4));
        auto held   = obj.native_handle();
        auto second = make_native_socket(AF_INET, SOCK_DGRAM);
        BOOST_TEST(second != invalid_native_socket);
        make_native_adoptable(second);
        BOOST_TEST(obj.assign(second) == error::already_open);
        BOOST_TEST(obj.assign(held) == error::already_open);
        BOOST_TEST(obj.native_handle() == held);
        BOOST_TEST(native_socket_valid(second));
        close_native_socket(second);
    }

    void run()
    {
        testAssignOnOpenIsAlreadyOpen();
        testRecvReportsIcmpRefusal();
        testConnectedShutdownSendSucceeds();
        testWaitWriteReady();
        testOversizedSendReportsError();
        testReceiveIntoSmallBufferCompletesOnce();
        testAssignConnectedFdCachesRemote();

        testConstruction();
        testOpen();
        testOpenV6();
        testMoveConstruct();
        testMoveAssign();
        testBind();
        testBindV6();
        testBindClosedSocket();
        testSetOptionClosedFails();
        testGetOptionClosedFails();
        testClosedOpsComplete();
        testBindAddressInUse();
        testBindNonLocalAddress();
        testClosedAccessorsReturnDefaults();
        testOpenIdempotent();
        testSetOption();
        testSendRecvLoopback();
        testSendRecvV6Loopback();
        testEchoLoopback();
        testMultipleDatagrams();
        testShutdown();
        testOptionFailureReported();
        testCancelRecv();
        testCloseWhileRecving();
        testStopTokenCancellation();
        testConcurrentSendRecv();
        testZeroByteDatagram();
        testEmptyBufferRecv();
        testEmptyBufferSend();
        testConnect();
        testConnectAutoOpen();
        testSendRecvConnected();
        testRecvPeek();
        testRecvFromPeek();
        testSendRecvConnectedV6();
        testCancelConnectedRecv();
        testMulticastLoopHops();
        testMulticastLoopHopsV6();
        testMulticastJoinV4();
        testMulticastLeaveV4();
        testMulticastJoinLeaveV6();
        testMulticastInterfaceV4();
        testMulticastInterfaceV6();
        testBufferSizeBoundary();
        testWrongProtocolNoDelayOnUdp();

        // Adoption and release
        testAssignBoundSocket();
        testAssignRejections();
        testAssignFailureKeepsSocket();
        testAssignOverOpenKeepsPending();
        testRelease();
        testReleaseClosedFails();
        testAssignV6();

        testDestroyWithQueuedDatagrams();
    }
};

COROSIO_BACKEND_TESTS(udp_socket_test, "boost.corosio.udp_socket")

} // namespace
} // namespace boost::corosio
