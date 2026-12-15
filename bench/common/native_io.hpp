//
// Copyright (c) 2026 Mohammad Nejati
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_BENCH_NATIVE_IO_HPP
#define BOOST_COROSIO_BENCH_NATIVE_IO_HPP

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <cerrno>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace bench {

// The socket calls of a C library that owns its socket: it transfers the
// bytes itself, non-blocking, and asks the application only to wait.

#ifdef _WIN32
using native_socket = SOCKET;
#else
using native_socket = int;
#endif

/// Returned by a transfer that could not make progress.
inline constexpr std::ptrdiff_t would_block = -1;

[[noreturn]] inline void
native_io_failed(char const* what)
{
#ifdef _WIN32
    int const code = ::WSAGetLastError();
#else
    int const code = errno;
#endif
    std::fprintf(stderr, "bench %s failed: error %d\n", what, code);
    std::abort();
}

/// Put the socket in non-blocking mode.
inline void
set_non_blocking(native_socket s)
{
#ifdef _WIN32
    u_long on = 1;
    if (::ioctlsocket(s, FIONBIO, &on) != 0)
        native_io_failed("ioctlsocket");
#else
    int const flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0 || ::fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0)
        native_io_failed("fcntl");
#endif
}

/// Connect the socket to a loopback port. Meant for datagram sockets,
/// where it only records the peer.
inline void
native_connect_loopback(native_socket s, std::uint16_t port)
{
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr const*>(&addr), sizeof(addr)) !=
        0)
        native_io_failed("connect");
}

/// Send one waiting datagram back to its sender. Returns false when
/// none waits.
inline bool
native_echo_datagram(native_socket s, void* p, std::size_t n)
{
    sockaddr_in from{};
#ifdef _WIN32
    int len     = sizeof(from);
    int const r = ::recvfrom(
        s, static_cast<char*>(p), static_cast<int>(n), 0,
        reinterpret_cast<sockaddr*>(&from), &len);
    if (r < 0)
    {
        if (::WSAGetLastError() == WSAEWOULDBLOCK)
            return false;
        native_io_failed("recvfrom");
    }
    if (::sendto(
            s, static_cast<char const*>(p), r, 0,
            reinterpret_cast<sockaddr const*>(&from), len) != r)
        native_io_failed("sendto");
#else
    socklen_t len = sizeof(from);
    auto const r =
        ::recvfrom(s, p, n, 0, reinterpret_cast<sockaddr*>(&from), &len);
    if (r < 0)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return false;
        native_io_failed("recvfrom");
    }
    if (::sendto(
            s, p, static_cast<std::size_t>(r), 0,
            reinterpret_cast<sockaddr const*>(&from), len) != r)
        native_io_failed("sendto");
#endif
    return true;
}

/// Send up to `n` bytes. Returns the count, or `would_block`.
inline std::ptrdiff_t
native_send(native_socket s, void const* p, std::size_t n)
{
#ifdef _WIN32
    int const r =
        ::send(s, static_cast<char const*>(p), static_cast<int>(n), 0);
    if (r >= 0)
        return r;
    if (::WSAGetLastError() == WSAEWOULDBLOCK)
        return would_block;
#else
    for (;;)
    {
        auto const r = ::send(s, p, n, MSG_NOSIGNAL);
        if (r >= 0)
            return r;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return would_block;
        break;
    }
#endif
    native_io_failed("send");
}

/// Receive up to `n` bytes. Returns the count, or `would_block`.
inline std::ptrdiff_t
native_recv(native_socket s, void* p, std::size_t n)
{
#ifdef _WIN32
    int const r = ::recv(s, static_cast<char*>(p), static_cast<int>(n), 0);
    if (r >= 0)
        return r;
    if (::WSAGetLastError() == WSAEWOULDBLOCK)
        return would_block;
#else
    for (;;)
    {
        auto const r = ::recv(s, p, n, 0);
        if (r >= 0)
            return r;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return would_block;
        break;
    }
#endif
    native_io_failed("recv");
}

/// Send a whole message that is known to fit the send buffer.
inline void
native_send_message(native_socket s, void const* p, std::size_t n)
{
    if (native_send(s, p, n) != static_cast<std::ptrdiff_t>(n))
    {
        std::fprintf(stderr, "bench send did not take the whole message\n");
        std::abort();
    }
}

} // namespace bench

#endif
