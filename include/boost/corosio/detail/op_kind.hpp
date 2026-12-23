//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_OP_KIND_HPP
#define BOOST_COROSIO_DETAIL_OP_KIND_HPP

#include <boost/corosio/wait_type.hpp>

#include <atomic>

namespace boost::corosio::detail {

/** Identify the kind of an awaited operation on an I/O object.

    An object allows one operation of each kind in flight. Public
    operations that share a backend operation record on any backend
    share a kind, so every backend refuses the same combinations.
    Accepts and datagram sends and receives have no kind: any number
    of them may be in flight.
*/
enum op_kind : unsigned char
{
    /// Reads and forward resolves.
    op_read,

    /// Writes and reverse resolves.
    op_write,

    /// Connects.
    op_connect,

    /// Readiness waits for reading, and signal or handle waits.
    op_wait_read,

    /// Readiness waits for writing.
    op_wait_write,

    /// Readiness waits for errors.
    op_wait_error
};

/// The number of operation kinds.
inline constexpr unsigned op_kind_count = 6;

/// Marks one kind of operation in flight on an I/O object.
using op_slot = std::atomic<bool>;

/// Return the kind of a readiness wait in direction `w`.
constexpr op_kind
wait_kind(wait_type w) noexcept
{
    // Every backend serves a kind outside the three with its error wait.
    switch (w)
    {
    case wait_type::read:
        return op_wait_read;
    case wait_type::write:
        return op_wait_write;
    default:
        return op_wait_error;
    }
}

} // namespace boost::corosio::detail

#endif
