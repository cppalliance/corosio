//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SKIP_ON_SUCCESS_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SKIP_ON_SUCCESS_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

#include <atomic>

namespace boost::corosio::detail {

/** Put a handle in `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode.

    @param h A handle registered with a completion port.

    @return `true` if the mode is now set.
*/
inline bool
enable_skip_on_success(HANDLE h) noexcept
{
    return ::SetFileCompletionNotificationModes(
               h, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) != FALSE;
}

/** Check a socket's provider against a remembered answer.

    @param s The socket to ask about when nothing is remembered.
    @param known 0 when nothing is remembered, 1 for a provider that
        returns IFS handles, -1 for one that does not. A successful
        query stores its answer here; a failed one stores nothing.

    @return `true` if the provider returns IFS handles.
*/
inline bool
socket_allows_skip_on_success(
    SOCKET s, std::atomic<signed char>& known) noexcept
{
    if (signed char const v = known.load(std::memory_order_relaxed))
        return v > 0;

    WSAPROTOCOL_INFOW info{};
    int len = sizeof(info);
    // A failed query says nothing of the provider, so the next socket
    // asks again; this one goes without the mode.
    if (::getsockopt(
            s, SOL_SOCKET, SO_PROTOCOL_INFOW, reinterpret_cast<char*>(&info),
            &len) != 0)
        return false;
    bool const ifs = (info.dwServiceFlags1 & XP1_IFS_HANDLES) != 0;
    known.store(ifs ? 1 : -1, std::memory_order_relaxed);
    return ifs;
}

/** Check that a socket's provider allows skip-on-success mode.

    A layered provider that does not return IFS handles may complete
    an operation without the kernel knowing, and in the mode its
    result would never arrive. An answer is remembered per family
    and type, since the provider catalog is process-wide.

    @param s A socket of the given family and type.
    @param family `AF_INET`, `AF_INET6` or `AF_UNIX`.
    @param type `SOCK_STREAM` or `SOCK_DGRAM`.

    @return `true` if the provider returns IFS handles.
*/
inline bool
socket_allows_skip_on_success(SOCKET s, int family, int type) noexcept
{
    int const f = family == AF_INET ? 0
        : family == AF_INET6        ? 1
        : family == AF_UNIX         ? 2
                                    : -1;
    int const t = type == SOCK_STREAM ? 0 : type == SOCK_DGRAM ? 1 : -1;
    if (f < 0 || t < 0)
        return false;

    static std::atomic<signed char> known[3][2] = {};
    return socket_allows_skip_on_success(s, known[f][t]);
}

/** Put a socket corosio opened in skip-on-success mode, if wanted.

    @param wanted The context's choice.
    @param s The socket, already registered with the port.
    @param family The socket's address family.
    @param type The socket's type.

    @return `true` if the mode is now set.
*/
inline bool
try_skip_on_success(bool wanted, SOCKET s, int family, int type) noexcept
{
    return wanted && socket_allows_skip_on_success(s, family, type) &&
        enable_skip_on_success(reinterpret_cast<HANDLE>(s));
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SKIP_ON_SUCCESS_HPP
