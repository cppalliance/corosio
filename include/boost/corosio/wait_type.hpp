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

    A hangup or a pending error satisfies `read` and `write`. The wait
    completes successfully and leaves the error for the next read or
    write to report.
*/
enum class wait_type
{
    /// Wait until the descriptor is ready for a non-blocking read.
    read,

    /// Wait until the descriptor is ready for a non-blocking write.
    write,

    /// Wait until the kernel reports an error condition
    /// (e.g. SO_ERROR is non-zero or an exceptional event is pending).
    /// On a socket the wait completes successfully on POSIX and leaves
    /// the error for the next read or write to report. On Windows it
    /// reports the error. A non-socket descriptor reports `EIO`.
    /// Error events are not buffered across operations: an error that
    /// fires before wait(error) is registered may be lost. Kernel
    /// semantics for what counts as an "error condition" vary by
    /// platform. Treat the contract as best-effort.
    error
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_WAIT_TYPE_HPP
