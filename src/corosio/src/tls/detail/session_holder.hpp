//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef SRC_TLS_DETAIL_SESSION_HOLDER_HPP
#define SRC_TLS_DETAIL_SESSION_HOLDER_HPP

#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_session.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <utility>

namespace boost::corosio {

namespace detail {

/** The full handshake that a client's sessions come from.

    A resumed handshake shows no certificate, so it relies on the checks
    of this one. The native context and the hostname identify those checks.
*/
struct session_origin
{
    /// Keeps `native_context` alive, so that no other can take its address.
    tls_context context;

    /// The engine's native context, unique to a backend and a `tls_context`.
    void const* native_context;

    /// The hostname that the server's certificate was checked against.
    std::string hostname;

    /// Set when a handshake that offered one of the sessions failed.
    mutable std::atomic<bool> failed{false};
};

/// A client session saved for a later handshake to resume.
struct session_holder
{
    /// The full handshake that the session comes from.
    std::shared_ptr<session_origin const> origin;

    /// The TLS library's own session object.
    std::shared_ptr<void> native;
};

/// Give the drivers access to the session behind a public handle.
struct tls_session_access
{
    /// Return a handle that shares @p holder.
    static tls_session
    make(std::shared_ptr<session_holder const> holder) noexcept
    {
        tls_session session;
        session.holder_ = std::move(holder);
        return session;
    }

    /// Return the holder behind @p session, or null for an empty handle.
    static session_holder const* get(tls_session const& session) noexcept
    {
        return session.holder_.get();
    }
};

} // namespace detail

} // namespace boost::corosio

#endif
