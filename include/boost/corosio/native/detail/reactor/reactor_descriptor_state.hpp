//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DESCRIPTOR_STATE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DESCRIPTOR_STATE_HPP

#include <boost/corosio/native/detail/reactor/reactor_events.hpp>
#include <boost/corosio/native/detail/reactor/reactor_op_base.hpp>
#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/capy/ex/coro_chain.hpp>

#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>

#include <atomic>
#include <cstdint>
#include <memory>

#include <errno.h>
#include <sys/socket.h>

namespace boost::corosio::detail {

/** Per-descriptor state shared across reactor backends.

    Tracks pending operations for a file descriptor. The fd is registered
    once with the reactor and stays registered until closed. Uses deferred
    I/O: the reactor sets ready_events atomically, then enqueues this state.
    When popped by the scheduler, invoke_deferred_io() performs I/O under
    the mutex and queues completed ops.

    Non-template: uses reactor_op_base pointers so the scheduler and
    descriptor_state code exist as a single copy in the binary regardless
    of how many backends are compiled in.

    @par Thread Safety
    The mutex protects operation pointers and ready flags. ready_events_
    and is_enqueued_ are atomic for lock-free reactor access.
*/
struct reactor_descriptor_state
    : scheduler_op
    , reactor_retirable
{
    /// Protects operation pointers and ready/cancel flags.
    /// Becomes a no-op in single-threaded mode.
    conditionally_enabled_mutex mutex{true};

    /// Pending read operation (guarded by `mutex`).
    reactor_op_base* read_op = nullptr;

    /// Pending write operation (guarded by `mutex`).
    reactor_op_base* write_op = nullptr;

    /// Pending connect operation (guarded by `mutex`).
    reactor_op_base* connect_op = nullptr;

    /// Pending wait-for-read operation (guarded by `mutex`).
    reactor_op_base* wait_read_op = nullptr;

    /// Pending wait-for-write operation (guarded by `mutex`).
    reactor_op_base* wait_write_op = nullptr;

    /// Pending wait-for-error operation (guarded by `mutex`).
    reactor_op_base* wait_error_op = nullptr;

    /// True if a read edge event arrived before an op was registered.
    bool read_ready = false;

    /// True if a write edge event arrived before an op was registered.
    bool write_ready = false;

    /** The last exceptional event was urgent data, not a fault.

        select reports pending urgent data as exceptional until a read
        passes the mark, level-triggered, so it stops watching the
        exceptional set for this fd until a read completes; otherwise
        one urgent byte spins the loop while a read is parked.
    */
    bool urgent_pending = false;

    /// Event mask set during registration (no mutex needed).
    std::uint32_t registered_events = 0;

    /// The reactor refused to watch this fd (e.g. /dev/null on epoll);
    /// its I/O never blocks, and an op that would park must not.
    bool unpollable = false;

    /// File descriptor this state tracks.
    int fd = -1;

    /// Accumulated ready events (set by reactor, read by scheduler).
    std::atomic<std::uint32_t> ready_events_{0};

    /// True while this state is queued in the scheduler's completed_ops.
    std::atomic<bool> is_enqueued_{false};

    /// Owning scheduler for posting completions.
    reactor_scheduler const* scheduler_ = nullptr;

    /// Prevents impl destruction while queued in the scheduler.
    detail::object_ref object_ref_;

    /// Add ready events atomically.
    /// Release pairs with the consumer's acquire exchange on
    /// ready_events_ so the consumer sees all flags. Acquire pairs with
    /// registration's release store, so a reactor pass on another
    /// thread sees the state registration initialized before handing
    /// it to the kernel. On x86 (TSO) this compiles to the same LOCK OR
    /// as relaxed.
    void add_ready_events(std::uint32_t ev) noexcept
    {
        ready_events_.fetch_or(ev, std::memory_order_acq_rel);
    }

    /// Invoke deferred I/O and dispatch completions.
    void operator()() override
    {
        invoke_deferred_io();
    }

    /// Move @p keep into this state if it is queued without one.
    void hand_off(object_ref& keep) noexcept override
    {
        // Locked even to read the flag: a popped invocation clears it at
        // the start of its critical section and still uses this state
        // until it unlocks, so an unlocked false does not mean idle.
        conditionally_enabled_mutex::scoped_lock lock(mutex);
        if (is_enqueued_.load(std::memory_order_acquire) && !object_ref_)
            object_ref_ = std::move(keep);
    }

    /// Destroy without invoking.
    /// Called during scheduler::shutdown() drain. Clear object_ref_ to break
    /// the self-referential cycle set by close_socket().
    void destroy() override
    {
        object_ref_.reset();
    }

    /** Perform deferred I/O and queue completions.

        Performs I/O under the mutex and queues completed ops. EAGAIN
        ops stay parked in their slot for re-delivery on the next
        edge event.
    */
    void invoke_deferred_io();
};

inline void
reactor_descriptor_state::invoke_deferred_io()
{
    detail::object_ref prevent_impl_destruction;
    capy::work_queue local_ops;
    // Read under the lock: once it drops, a retired owner may be
    // recycled, so nothing below touches this state.
    reactor_scheduler const* sched = nullptr;

    {
        conditionally_enabled_mutex::scoped_lock lock(mutex);
        sched = scheduler_;

        // Must clear is_enqueued_ and move object_ref_ under the same
        // lock that processes I/O. close_socket() checks is_enqueued_
        // under this mutex — without atomicity between the flag store
        // and the ref move, close_socket() could see is_enqueued_==false,
        // skip setting object_ref_, and destroy the impl under us.
        prevent_impl_destruction = std::move(object_ref_);
        is_enqueued_.store(false, std::memory_order_release);

        std::uint32_t ev = ready_events_.exchange(0, std::memory_order_acquire);
        if (ev == 0)
        {
            // Mutex unlocks here; compensate for work_cleanup's decrement
            scheduler_->compensating_work_started();
            return;
        }

        int err = 0;
        if (ev & reactor_event_error)
        {
            // Force the read/write dispatch below to run: an
            // edge-triggered EPOLLERR can arrive alone, and without this
            // a parked op never calls perform_io() and, the edge being
            // one-shot, never gets another chance -- a permanent hang.
            // Every parked op then re-runs its own syscall or probe.
            //
            // Assumes at least one parked op's own syscall makes
            // non-EAGAIN progress; if every op re-parks with EAGAIN this
            // sticky error is never redelivered and they hang. No such
            // case is known -- a future descriptor type that hits one
            // should be handled here.
            ev |= reactor_event_read | reactor_event_write;

            // SO_ERROR clears on read, so take it only for a parked op
            // that reports it. A wait reports readiness and leaves the
            // error for the next read or write to name; reading it here
            // with nothing to report it to would turn a reset into a
            // clean EOF.
            bool const reports_error = read_op || write_op || connect_op;
            socklen_t len            = sizeof(err);
            if (reports_error &&
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
            {
                // Non-socket fd (pipe, chardev, ...): no SO_ERROR, so
                // let the op's own syscall name the real failure.
                err = (errno == ENOTSOCK) ? 0 : errno;
            }
            // select raises its exceptional set for out-of-band/urgent
            // data as well as for genuine faults; on a healthy socket the
            // probe then reads SO_ERROR == 0. Faulting a pending read or
            // write on that is wrong, so an I/O operation completes only
            // on a real (non-zero) error. wait(error) still names a code
            // below.
            if (err == 0 && !wait_error_op)
                urgent_pending = true;
        }

        if (ev & reactor_event_read)
        {
            if (read_op)
            {
                auto* rd = read_op;
                if (err)
                    rd->complete(err, 0);
                else
                    rd->perform_io();

                if (rd->errn == EAGAIN || rd->errn == EWOULDBLOCK)
                {
                    rd->errn = 0;
                }
                else
                {
                    read_op        = nullptr;
                    urgent_pending = false;
                    local_ops.push(rd);
                }
            }
            else
            {
                read_ready = true;
            }

            // The event does not prove the socket is still readable: a
            // parked read op above may have drained it, or a speculative
            // read consumed the data before this dispatch ran. The wait
            // op's perform_io() re-probes and reports EAGAIN to stay
            // parked.
            if (wait_read_op)
            {
                auto* wo = wait_read_op;
                wo->perform_io();

                if (wo->errn == EAGAIN || wo->errn == EWOULDBLOCK)
                {
                    wo->errn = 0;
                }
                else
                {
                    wait_read_op   = nullptr;
                    urgent_pending = false;
                    local_ops.push(wo);
                }
            }
        }
        if (ev & reactor_event_write)
        {
            bool had_write_op = (connect_op || write_op);
            // A writable event on a socket still in SYN_SENT (e.g. the
            // spurious pre-connect readiness of a fresh socket) must
            // not complete the connect; perform_io() reports EAGAIN
            // until a peer is actually established.
            if (connect_op)
            {
                auto* cn = connect_op;
                if (err)
                    cn->complete(err, 0);
                else
                    cn->perform_io();

                if (cn->errn == EAGAIN || cn->errn == EWOULDBLOCK)
                {
                    cn->errn = 0;
                }
                else
                {
                    connect_op = nullptr;
                    local_ops.push(cn);
                }
            }
            if (write_op)
            {
                auto* wr = write_op;
                if (err)
                    wr->complete(err, 0);
                else
                    wr->perform_io();

                if (wr->errn == EAGAIN || wr->errn == EWOULDBLOCK)
                {
                    wr->errn = 0;
                }
                else
                {
                    write_op = nullptr;
                    local_ops.push(wr);
                }
            }
            if (!had_write_op)
                write_ready = true;

            // Same re-probe discipline as the wait-for-read dispatch.
            if (wait_write_op)
            {
                auto* wo = wait_write_op;
                wo->perform_io();

                if (wo->errn == EAGAIN || wo->errn == EWOULDBLOCK)
                {
                    wo->errn = 0;
                }
                else
                {
                    wait_write_op = nullptr;
                    local_ops.push(wo);
                }
            }
        }
        // Complete a parked wait-for-error on any error condition.
        if (ev & reactor_event_error)
        {
            if (wait_error_op)
            {
                // A socket's next read or write names the condition. A
                // non-socket has no such operation to report a hangup,
                // so the wait names EIO; SO_TYPE tells the two apart
                // without consuming anything.
                int werr      = 0;
                int type      = 0;
                socklen_t len = sizeof(type);
                if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0)
                    werr = (errno == ENOTSOCK) ? EIO : errno;
                wait_error_op->complete(werr, 0);
                local_ops.push(std::exchange(wait_error_op, nullptr));
            }
        }
        if (err)
        {
            if (read_op)
            {
                read_op->complete(err, 0);
                local_ops.push(std::exchange(read_op, nullptr));
            }
            if (write_op)
            {
                write_op->complete(err, 0);
                local_ops.push(std::exchange(write_op, nullptr));
            }
            if (connect_op)
            {
                connect_op->complete(err, 0);
                local_ops.push(std::exchange(connect_op, nullptr));
            }
        }
    }

    // Execute first handler inline — the scheduler's work_cleanup
    // accounts for this as the "consumed" work item.
    capy::work_item first = local_ops.pop();
    if (first)
    {
        sched->post_deferred_completions(local_ops);
        first.resume();
    }
    else
    {
        sched->compensating_work_started();
    }
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DESCRIPTOR_STATE_HPP
