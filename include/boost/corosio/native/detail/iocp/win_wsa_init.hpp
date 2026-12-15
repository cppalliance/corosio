//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_WSA_INIT_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_WSA_INIT_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/detail/except.hpp>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

namespace boost::corosio::detail {

/** RAII class for Winsock initialization.

    Uses C++11 thread-safe function-local static initialization to
    ensure WSAStartup is called once before any socket operations.
    Winsock is held for the life of the process and never released
    with WSACleanup: an asynchronous GetAddrInfoExW keeps settling
    inside ws2_32 past its completion routine, with no way to observe
    when, and a WSACleanup under it faults on a system DNS thread.
    Process teardown reclaims Winsock without it.

    Derive from this class to ensure Winsock is initialized before
    any socket operations.
*/
class BOOST_COROSIO_DECL win_wsa_init
{
protected:
    inline win_wsa_init();
    inline ~win_wsa_init();

    win_wsa_init(win_wsa_init const&)            = delete;
    win_wsa_init& operator=(win_wsa_init const&) = delete;
};

inline void
win_wsa_ensure_init()
{
    [[maybe_unused]] static bool const initialized = []() -> bool {
        WSADATA wsaData;
        int result = ::WSAStartup(MAKEWORD(2, 2), &wsaData);
        if (result != 0)
            throw_system_error(make_err(result));
        return true;
    }();
}

inline win_wsa_init::win_wsa_init()
{
    win_wsa_ensure_init();
}

inline win_wsa_init::~win_wsa_init() = default;

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_WSA_INIT_HPP
