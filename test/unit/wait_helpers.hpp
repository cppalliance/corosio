//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TEST_WAIT_HELPERS_HPP
#define BOOST_COROSIO_TEST_WAIT_HELPERS_HPP

#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <system_error>
#include <tuple>
#include <utility>

#if BOOST_COROSIO_POSIX
#include <poll.h>
#include <sys/socket.h>
#else
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <ws2tcpip.h>
#endif

#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio::test {

/// The outcome of one wait, as `record_wait` stores it.
struct wait_result
{
    bool done = false;
    std::error_code ec;
};

/// Wait for `k` on `s` and record the outcome in `r`.
template<class Socket>
capy::task<>
record_wait(Socket& s, wait_type k, wait_result& r)
{
    auto [ec] = co_await s.wait(k);
    r.ec      = ec;
    r.done    = true;
}

/** Run handlers until `flag` is set.

    Bounds a hang, not a timing assertion: an idle context or a busy
    one that never sets the flag both give up, so a spinning loop fails
    the check after it instead of the whole run.
*/
inline void
pump_until(io_context& ioc, bool const& flag)
{
    auto const give_up =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!flag && std::chrono::steady_clock::now() < give_up &&
           ioc.run_one_for(std::chrono::seconds(5)) != 0)
    {
    }
    ioc.restart();
}

/** Run the handlers that are ready now, so a wait just started parks.

    Bounded, unlike `poll()`: a loop that keeps producing work fails the
    check after it instead of hanging the run.
*/
inline void
park(io_context& ioc)
{
    for (int i = 0; i < 1000 && ioc.poll_one() != 0; ++i)
    {
    }
    ioc.restart();
}

/// Run for a moment, to show that something stays pending.
inline void
settle(io_context& ioc)
{
    std::ignore = ioc.run_for(std::chrono::milliseconds(50));
    ioc.restart();
}

/// Return true if the descriptor currently accepts a non-blocking write.
inline bool
socket_writable(native_handle_type fd) noexcept
{
#if BOOST_COROSIO_POSIX
    ::pollfd pfd{};
    pfd.fd     = static_cast<int>(fd);
    pfd.events = POLLOUT;
    return ::poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT) != 0;
#else
    WSAPOLLFD pfd{};
    pfd.fd     = static_cast<SOCKET>(fd);
    pfd.events = POLLWRNORM;
    return ::WSAPoll(&pfd, 1, 0) == 1 && (pfd.revents & POLLWRNORM) != 0;
#endif
}

/// Shrink a socket buffer so the peer's window closes after a few writes.
inline void
shrink_socket_buffer(native_handle_type fd, int optname) noexcept
{
    int size = 4096;
#if BOOST_COROSIO_POSIX
    ::setsockopt(
        static_cast<int>(fd), SOL_SOCKET, optname, &size, sizeof(size));
#else
    ::setsockopt(
        static_cast<SOCKET>(fd), SOL_SOCKET, optname,
        reinterpret_cast<char const*>(&size), sizeof(size));
#endif
}

/** Fill the descriptor's send buffer until the peer's window closes.

    A single refusal is not proof of a stall: bytes still in flight
    can free space again without the peer reading anything, which
    would let a write wait complete with no drain. Keep writing until
    a poll probe agrees the socket is unwritable.

    @param fd The descriptor to fill.

    @return The number of bytes accepted, or zero if the platform
    kept accepting past the cap or never settled into a stall.
*/
inline std::size_t
fill_send_buffer(native_handle_type fd)
{
    constexpr std::size_t cap = 1u << 22;
    constexpr int spin_max    = 1000;

    char blob[4096]    = {};
    std::size_t filled = 0;
    int spins          = 0;

#if !BOOST_COROSIO_POSIX
    // Overlapped sockets are blocking by default; a full send buffer
    // would stall the test thread instead of refusing the write.
    u_long nonblocking = 1;
    ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &nonblocking);
#endif

    for (;;)
    {
#if BOOST_COROSIO_POSIX
#if defined(MSG_NOSIGNAL)
        constexpr int flags = MSG_DONTWAIT | MSG_NOSIGNAL;
#else
        constexpr int flags = MSG_DONTWAIT;
#endif
        auto n       = ::send(static_cast<int>(fd), blob, sizeof(blob), flags);
        bool refused = n < 0;
        if (refused)
        {
            BOOST_TEST(errno == EAGAIN || errno == EWOULDBLOCK);
        }
#else
        auto n = ::send(
            static_cast<SOCKET>(fd), blob, static_cast<int>(sizeof(blob)), 0);
        bool refused = n == SOCKET_ERROR;
        if (refused)
        {
            BOOST_TEST(::WSAGetLastError() == WSAEWOULDBLOCK);
        }
#endif
        if (refused)
        {
            if (!socket_writable(fd))
                break;
            if (++spins > spin_max)
            {
                // Refusals the poll keeps disagreeing with never
                // establish a stall, so the caller has nothing to
                // test: report no fill and let it skip.
                filled = 0;
                break;
            }
            continue;
        }
        spins = 0;
        filled += static_cast<std::size_t>(n);
        if (filled > cap)
        {
            filled = 0;
            break;
        }
    }

#if !BOOST_COROSIO_POSIX
    nonblocking = 0;
    ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &nonblocking);
#endif
    return filled;
}

/** Create a connected pair whose socket buffers are pinned small.

    The receive window is negotiated during the handshake, and buffer
    options set on an established socket no longer bind it: Darwin in
    particular keeps growing the receive side, so a "full" send buffer
    drains again without the peer reading anything. Shrinking the
    listener and the client before the handshake makes the
    backpressure real on every platform.
*/
template<class Socket = tcp_socket>
std::pair<Socket, Socket>
make_backpressured_pair(io_context& ioc, bool shrink = true)
{
    auto ex = ioc.get_executor();

    std::error_code accept_ec;
    std::error_code connect_ec;
    bool accept_done  = false;
    bool connect_done = false;

    tcp_acceptor acc(ioc);
    BOOST_TEST(!acc.open());
    must_ok(acc.set_option(socket_option::reuse_address(true)));
    if (shrink)
    {
        shrink_socket_buffer(acc.native_handle(), SO_SNDBUF);
        shrink_socket_buffer(acc.native_handle(), SO_RCVBUF);
    }
    auto bec = acc.bind(endpoint(ipv4_address::loopback(), 0));
    BOOST_TEST(!bec);
    auto lec = acc.listen();
    BOOST_TEST(!lec);
    auto port = acc.local_endpoint().port();

    Socket s1(ioc);
    Socket s2(ioc);
    BOOST_TEST(!s2.open());
    if (shrink)
    {
        shrink_socket_buffer(s2.native_handle(), SO_SNDBUF);
        shrink_socket_buffer(s2.native_handle(), SO_RCVBUF);
    }

    auto acceptor_task = [&]() -> capy::task<> {
        auto [ec]   = co_await acc.accept(s1);
        accept_ec   = ec;
        accept_done = true;
    };
    auto connect_task = [&]() -> capy::task<> {
        auto [ec] =
            co_await s2.connect(endpoint(ipv4_address::loopback(), port));
        connect_ec   = ec;
        connect_done = true;
    };
    capy::run_async(ex)(acceptor_task());
    capy::run_async(ex)(connect_task());
    pump_until(ioc, accept_done);
    pump_until(ioc, connect_done);

    BOOST_TEST(accept_done && !accept_ec);
    BOOST_TEST(connect_done && !connect_ec);
    return {std::move(s1), std::move(s2)};
}

} // namespace boost::corosio::test

#endif
