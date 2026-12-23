//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_IO_CORE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_IO_CORE_HPP

#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/native/detail/reactor/reactor_op_base.hpp>

#include <atomic>
#include <cstring>
#include <system_error>
#include <utility>

#include <errno.h>

/* Shared reactor I/O protocol.

   One implementation of the register/park/cancel/teardown protocol
   for every reactor-backed object -- stream and datagram sockets,
   acceptors, and posix descriptors -- over a backend's
   descriptor_state. Asio keeps the same protocol in its reactor
   (start_op, cancel_ops, deregister_descriptor); services and the
   objects' own verbs stay per type.

   Derived supplies its ops through for_each_op and is an
   io_object::implementation whose callers hold a reference on it.
   Parked ops are found through the descriptor_state slots, so an op
   need not live in a field of Derived.
*/

namespace boost::corosio::detail {

/** CRTP base holding the reactor parking and cancel protocol.

    @tparam Derived   The concrete object type (CRTP).
    @tparam Service   The backend service that owns Derived.
    @tparam DescState The backend's descriptor_state type.
*/
template<class Derived, class Service, class DescState>
class reactor_io_core
{
    Derived* self_ptr() noexcept
    {
        return static_cast<Derived*>(this);
    }

protected:
    // NOLINTNEXTLINE(bugprone-crtp-constructor-accessibility)
    explicit reactor_io_core(Service& svc) noexcept : svc_(svc) {}

    Service& svc_;

public:
    /// Per-descriptor state for persistent reactor registration.
    DescState desc_state_;

    /** Cancel a single pending operation.

        Claims the operation from its descriptor_state slot under
        the mutex and posts it to the scheduler as cancelled.
    */
    void cancel_single_op(reactor_op_base& op) noexcept
    {
        op.request_cancel();

        bool claimed = false;
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            desc_state_.for_each_slot([&](auto& slot) {
                if (!claimed)
                    claimed = unpark(slot, &op);
            });
            if (claimed)
                svc_.scheduler().cancel_posting_begin();
            // Not in the slot: request_cancel() above already set
            // op.cancelled, which register_op consults before parking
            // and the completion decode consults on delivery. Latching
            // a descriptor flag here instead would outlive this op and
            // cancel the next wait in the same direction.
        }
        if (claimed)
        {
            op.object_ref_ = detail::object_ref(self_ptr());
            svc_.scheduler().post_counted(&op);
            svc_.scheduler().cancel_posting_end();
        }
    }

protected:
    /** Clear every slot and register @a fd with the reactor.

        @return The reactor's refusal, in which case the state is left
            unregistered.
    */
    std::error_code register_fd(int fd) noexcept
    {
        {
            // A completion from an earlier registration may still read
            // these under the mutex.
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            desc_state_.fd = fd;
            desc_state_.for_each_slot([](auto& slot) { forget(slot); });
        }
        if (auto ec = svc_.scheduler().register_descriptor(fd, &desc_state_))
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            desc_state_.fd                = -1;
            desc_state_.registered_events = 0;
            return ec;
        }
        return {};
    }

    /** Register an op with the reactor.

        Handles cached edge events. Called on the EAGAIN/EINPROGRESS
        path when speculative I/O failed.
    */
    template<class Op, class Slot>
    void register_op(
        Op& op,
        Slot& desc_slot,
        bool& ready_flag,
        bool is_write_direction = false) noexcept
    {
        svc_.scheduler().work_started_for_io();
        if (park_op(op, desc_slot, ready_flag, is_write_direction))
            return;
        // Posted after the descriptor lock is released: the scheduler
        // takes its own lock before descriptor locks.
        svc_.scheduler().post_counted(&op);
    }

    /** Start an op behind the ops already parked in @a q.

        For a kind that allows several ops in flight, called instead
        of the speculative attempt when `q.maybe_nonempty()`: trying
        the I/O now would overtake the parked ops. @a op is fully
        prepared and has not been tried.
    */
    template<class Op>
    void start_behind(
        Op& op,
        reactor_op_queue& q,
        bool& ready_flag,
        bool is_write_direction = false) noexcept
    {
        svc_.scheduler().work_started_for_io();
        bool cancelled = false;
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            // A cancelled op must not park: nothing would claim it.
            cancelled = op.cancelled.load(std::memory_order_acquire);
            if (!cancelled && !q.empty())
            {
                // Select already watches this direction for the head.
                q.push(&op);
                return;
            }
        }
        // LCOV_EXCL_START: the hint is exact on the thread that parks and
        // completes the ops; only another thread can have drained the
        // queue, or cancelled the op, since the caller looked.
        if (!cancelled)
        {
            op.perform_io();
            if (op.errn == EAGAIN || op.errn == EWOULDBLOCK)
            {
                op.errn = 0;
                if (park_op(op, q, ready_flag, is_write_direction))
                    return;
            }
        }
        svc_.scheduler().post_counted(&op);
        // LCOV_EXCL_STOP
    }

    /// Cancel every pending operation.
    void cancel_all() noexcept
    {
        self_ptr()->for_each_op([](auto& op) { op.request_cancel(); });

        reactor_op_queue claimed;
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            desc_state_.for_each_slot(
                [&](auto& slot) { unpark_all(slot, claimed); });
        }
        post_claimed(claimed);
    }

    /** Cancel every operation, drop the reactor registration, and
        claim every parked op for teardown.

        Deregistration hands a reference to the scheduler, which keeps
        the object alive while a reactor pass may still deliver an
        event for the descriptor. Afterwards the descriptor state reads
        as closed, so the caller may close or release the fd.
    */
    void abandon_all() noexcept
    {
        self_ptr()->for_each_op([](auto& op) { op.request_cancel(); });

        int fd          = -1;
        bool registered = false;
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            fd         = desc_state_.fd;
            registered = desc_state_.registered_events != 0;
        }
        if (fd >= 0 && registered)
        {
            svc_.scheduler().deregister_descriptor(fd);
            svc_.scheduler().retire_descriptor(
                desc_state_, detail::object_ref(self_ptr()));
        }

        reactor_op_queue claimed;
        {
            conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
            desc_state_.for_each_slot(
                [&](auto& slot) { unpark_all(slot, claimed); });
            desc_state_.read_ready  = false;
            desc_state_.write_ready = false;
            // Cleared before the fd is closed: a queued completion reads
            // it under this mutex, and the number can be reused once
            // closed.
            desc_state_.fd                = -1;
            desc_state_.registered_events = 0;
            desc_state_.unpollable        = false;
        }
        post_claimed(claimed);
    }

    /** Reset the descriptor state a recycled object starts from.

        Every field is reset rather than asserted so a debug build may
        poison them on retirement. References and the queued flag are
        asserted: nothing may hold one once the count reached zero.
    */
    void reset_desc_state() noexcept
    {
        desc_state_.fd                = -1;
        desc_state_.registered_events = 0;
        desc_state_.unpollable        = false;
        desc_state_.for_each_slot([](auto& slot) { forget(slot); });
        desc_state_.read_ready        = false;
        desc_state_.write_ready       = false;
        desc_state_.urgent_pending    = false;
        BOOST_COROSIO_ASSERT(!desc_state_.object_ref_);
        BOOST_COROSIO_ASSERT(!desc_state_.retired_ref_);
        BOOST_COROSIO_ASSERT(!desc_state_.dropped_ref_);
        BOOST_COROSIO_ASSERT(
            !desc_state_.is_enqueued_.load(std::memory_order_relaxed));
    }

#if !defined(NDEBUG)
    /** Poison the descriptor fields `reset_desc_state()` re-initializes.

        Leaves the mutex, the atomics, `scheduler_`, the references and
        the retirement links alone: the scheduler and `recycle()` may
        still read them.
    */
    void poison_desc_state() noexcept
    {
        auto smash = [](auto& field) {
            std::memset(static_cast<void*>(&field), 0xDB, sizeof(field));
        };
        smash(desc_state_.fd);
        smash(desc_state_.registered_events);
        smash(desc_state_.unpollable);
        smash(desc_state_.connect_op);
        smash(desc_state_.wait_read_op);
        smash(desc_state_.wait_write_op);
        smash(desc_state_.wait_error_op);
        smash(desc_state_.read_ready);
        smash(desc_state_.write_ready);
    }
#endif

private:
    // Slot primitives: a slot is a single pointer, for kinds that allow
    // one op in flight, or a queue, for kinds that allow several.

    static void park(reactor_op_base*& slot, reactor_op_base* op) noexcept
    {
        slot = op;
    }

    static void park(reactor_op_queue& slot, reactor_op_base* op) noexcept
    {
        slot.push(op);
    }

    static bool unpark(reactor_op_base*& slot, reactor_op_base* op) noexcept
    {
        if (slot != op)
            return false;
        slot = nullptr;
        return true;
    }

    static bool unpark(reactor_op_queue& slot, reactor_op_base* op) noexcept
    {
        return slot.remove(op);
    }

    static void
    unpark_all(reactor_op_base*& slot, reactor_op_queue& out) noexcept
    {
        if (slot)
            out.push(std::exchange(slot, nullptr));
    }

    static void
    unpark_all(reactor_op_queue& slot, reactor_op_queue& out) noexcept
    {
        out.splice(slot);
    }

    static void forget(reactor_op_base*& slot) noexcept
    {
        slot = nullptr;
    }

    static void forget(reactor_op_queue& slot) noexcept
    {
        slot.clear();
    }

    /** Park @a op unless it can complete now.

        @return True if parked; false if the caller must post it.
    */
    template<class Op, class Slot>
    bool park_op(
        Op& op,
        Slot& desc_slot,
        bool& ready_flag,
        bool is_write_direction) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(desc_state_.mutex);
        if (ready_flag)
        {
            ready_flag = false;
            op.perform_io();
            if (op.errn != EAGAIN && op.errn != EWOULDBLOCK)
                return false;
            op.errn = 0;
        }

        if (op.cancelled.load(std::memory_order_acquire))
            return false;

        if (desc_state_.unpollable)
        {
            // Nothing will ever report readiness for this fd.
            op.complete(EOPNOTSUPP, 0);
            return false;
        }

        if (is_write_direction)
        {
            if (auto ec = svc_.scheduler().ensure_write_registered(
                    desc_state_.fd, &desc_state_))
            {
                op.complete(ec.value(), 0);
                return false;
            }
        }

        park(desc_slot, &op);
        // Select rebuilds its fd_sets from parked ops only, so parking
        // must wake it, under the lock: once released, the op can
        // complete and its context be destroyed. Compiled away for
        // epoll and kqueue.
        if constexpr (Service::needs_park_notification)
            svc_.scheduler().notify_reactor();
        return true;
    }

    void post_claimed(reactor_op_queue& claimed) noexcept
    {
        while (auto* op = claimed.pop())
        {
            op->object_ref_ = detail::object_ref(self_ptr());
            svc_.scheduler().post_counted(op);
        }
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_IO_CORE_HPP
