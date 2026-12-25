//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_COMPLETION_KEY_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_COMPLETION_KEY_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

namespace boost::corosio::detail {

/** IOCP completion key values.

    These integer values are used as the completion key parameter
    when calling CreateIoCompletionPort and PostQueuedCompletionStatus.
    The run loop dispatches based on these values using a switch.

    All I/O handles are registered with key_io (0), and dispatch
    happens via the function pointer in the overlapped_op structure.
    The poller's helper handles are registered with key_poll. The other
    keys are for internal scheduler signals.
*/
enum completion_key : ULONG_PTR
{
    /** I/O operation completed. OVERLAPPED* points to overlapped_op. */
    key_io = 0,

    /** Timer or deferred operation wakeup signal. */
    key_wake_dispatch = 1,

    /** Scheduler stop/shutdown signal. */
    key_shutdown = 2,

    /** Operation completed with results pre-stored in OVERLAPPED fields.
        Used when posting completions after synchronous completion. */
    key_result_stored = 3,

    /** Posted scheduler_op*. OVERLAPPED* is actually a scheduler_op*. */
    key_posted = 4,

    /** Posted capy::work_item node. OVERLAPPED* is actually the
        work_node* from work_item::release(). */
    key_continuation = 5,

    /** A socket's poll request completed. OVERLAPPED* points to its
        win_afd_request. */
    key_poll = 6,

    /** The timers' wait packet: the waitable timer fired. */
    key_timer = 7
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_COMPLETION_KEY_HPP
