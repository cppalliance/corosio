//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TLS_SESSION_HPP
#define BOOST_COROSIO_TLS_SESSION_HPP

#include <memory>

namespace boost::corosio {

namespace detail {
struct session_holder;
struct tls_session_access;
} // namespace detail

/** Holds a TLS session that a later connection can resume.

    A client takes a session from one stream with
    @ref tls_stream::session. It gives the session to the stream of its
    next connection to the same server with @ref tls_stream::set_session.
    Resuming a session makes the handshake cheaper, because the server
    does not send its certificate again.

    This class is a shared handle. Copies share the same session, which
    stays valid after the stream it came from is destroyed. A session
    exists in memory only and cannot be serialized.

    @par Thread Safety
    Distinct objects: Safe, including copies that share a session.@n
    Shared objects: Unsafe.

    @see @ref tls_stream::session, @ref tls_stream::set_session
*/
class tls_session
{
    friend struct detail::tls_session_access;

    std::shared_ptr<detail::session_holder const> holder_;

public:
    /// Construct an empty handle, which holds no session.
    tls_session() noexcept = default;

    /// Return `true` if the handle holds a session.
    explicit operator bool() const noexcept
    {
        return holder_ != nullptr;
    }
};

} // namespace boost::corosio

#endif
