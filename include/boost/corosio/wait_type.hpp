//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_WAIT_TYPE_HPP
#define BOOST_COROSIO_WAIT_TYPE_HPP

namespace boost::corosio {

/** Selects the condition that completes a `wait()` operation.

    Passed to the `wait()` of sockets, acceptors and
    @ref posix_stream_descriptor to select which readiness condition
    to await before returning.

    A wait reports readiness and nothing else. It completes with no
    error when its condition holds, whether it held when the wait
    started or arrived while the wait was pending. It leaves any
    pending error for the next read or write to report. Besides
    cancellation, it fails only when it cannot wait at all. That happens
    on a closed object, on one that does not support the wait, or when
    the system refuses what the wait needs.

    A hangup satisfies every kind: this side shutting down both
    directions, each side shutting down its send direction, or the
    connection reset. The peer shutting down its send direction alone
    satisfies only `read`.

    One wait of each kind may be pending at a time.

    @note A few conditions are the kernel's to report and differ by
    platform, such as urgent data that arrives after the wait started.
    The Readiness Wait guide lists them.
*/
enum class wait_type
{
    /** Wait until a read would not block.

        Satisfied by data, the peer's shutdown of its send direction,
        this side's shutdown of its receive direction, a pending error
        or a hangup.
    */
    read,

    /** Wait until a write would not block.

        Satisfied by room in the send buffer, this side's shutdown of
        its send direction, a pending error or a hangup.
    */
    write,

    /** Wait until an exceptional condition holds.

        Satisfied by out-of-band data, a pending error, such as a reset
        or a refused connect, or a hangup.
    */
    error
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_WAIT_TYPE_HPP
