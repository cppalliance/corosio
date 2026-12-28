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

/** A client session saved for a later handshake to resume.

    A resumed handshake shows no certificate, so it relies on the checks
    of the handshake that created the session. The native context and the
    hostname identify those checks.
*/
struct session_holder
{
    /// Keeps `native_context` alive, so that no other can take its address.
    tls_context context;

    /// The engine's native context, unique to a backend and a `tls_context`.
    void const* native_context;

    /// The TLS library's own session object.
    std::shared_ptr<void> native;

    /// The hostname that the server's certificate was checked against.
    std::string hostname;

    /// Set when a handshake that offered this session failed.
    mutable std::atomic<bool> failed{false};

    /// Construct from what an engine saved and the checks it passed.
    session_holder(
        tls_context context_,
        void const* native_context_,
        std::shared_ptr<void> native_,
        std::string hostname_)
        : context(std::move(context_))
        , native_context(native_context_)
        , native(std::move(native_))
        , hostname(std::move(hostname_))
    {
    }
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
