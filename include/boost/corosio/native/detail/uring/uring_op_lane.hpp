//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_LANE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_LANE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/native/detail/op_cache.hpp>

#include <atomic>

namespace boost::corosio::detail {

/** Order one kind of operation on an io_uring object.

    For a kind that allows several operations in flight, such as a
    datagram socket's sends. One operation of the kind is with the
    kernel at a time; each started behind it waits here and is
    submitted when the one ahead completes, so they complete in the
    order they started, and an operation submitted alone never
    overtakes another. Records come from an `op_cache`.

    `Op` provides `bool lane_owner` and `uring_op_lane* lane`.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Safe.

    @tparam Op The operation record type.
*/
template<class Op>
class uring_op_lane
{
    op_cache<Op> cache_;
    intrusive_queue<scheduler_op> waiting_;
    mutable conditionally_enabled_mutex mutex_;
    std::atomic<bool> busy_{false};

public:
    uring_op_lane() = default;

    uring_op_lane(uring_op_lane const&)            = delete;
    uring_op_lane& operator=(uring_op_lane const&) = delete;

    /// Enable or disable locking; set before the lane is used.
    void set_locking(bool enabled) noexcept
    {
        mutex_.set_enabled(enabled);
    }

    /** Check, without the lock, whether an operation may be with the
        kernel or waiting.

        Exact on a single-threaded context. Otherwise it may be stale;
        a caller acting on a false result can only overtake operations
        started concurrently on another thread.
    */
    bool maybe_busy() const noexcept
    {
        return busy_.load(std::memory_order_relaxed);
    }

    /// Take a record not in use.
    Op& acquire() noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        Op& op        = cache_.acquire();
        op.lane       = this;
        op.lane_owner = false;
        return op;
    }

    /// Return a record whose operation completed.
    void release(Op& op) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        cache_.release(op);
    }

    /// What @ref claim_or_wait decided for an operation.
    enum class claim
    {
        /// The caller owns the lane and must submit the operation.
        submit,

        /// The operation waits behind the owner. It belongs to the
        /// lane now: the caller must not touch it again.
        queued,

        /// The operation was cancelled before it could wait, and is
        /// not queued; the caller completes it.
        cancelled
    };

    /** Make @p op the one with the kernel, or queue it behind it.

        A cancel that ran before the operation could be queued found
        nothing to withdraw, so a cancelled operation is never queued.
        The check is made under the lock a withdrawal takes.
    */
    claim claim_or_wait(Op& op) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        if (!busy_.load(std::memory_order_relaxed))
        {
            busy_.store(true, std::memory_order_relaxed);
            op.lane_owner = true;
            return claim::submit;
        }
        if (op.cancelled.load(std::memory_order_acquire))
            return claim::cancelled; // LCOV_EXCL_LINE thread race
        waiting_.push(&op);
        return claim::queued;
    }

    /** Hand the lane on from a completed owner.

        The next waiting operation, if any, becomes the owner and is
        passed to @p submit while the lane is still locked. Close and
        cancel take the same lock to withdraw the waiting operations,
        so they either withdraw this one or find it linked to the
        ring, never in between.

        @param submit Called with the new owner to link it to the ring.
            It must not take the lane's lock.
    */
    template<class Submit>
    void finish(Submit submit) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        auto* next = static_cast<Op*>(waiting_.pop());
        if (!next)
        {
            busy_.store(false, std::memory_order_relaxed);
            return;
        }
        next->lane_owner = true;
        submit(*next);
    }

    /** Take @p op out of the queue if it is still waiting.

        @return True if @p op was waiting; it is no longer queued and
            the caller completes it.
    */
    bool withdraw(Op& op) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        return waiting_.remove(&op);
    }

    /** Take every waiting operation out of the queue.

        @param fn Called with each, oldest first, after the lock is
            released.
    */
    template<class Fn>
    void withdraw_all(Fn fn) noexcept
    {
        intrusive_queue<scheduler_op> taken;
        {
            conditionally_enabled_mutex::scoped_lock lock(mutex_);
            taken.splice(waiting_);
        }
        while (auto* op = taken.pop())
            fn(*static_cast<Op*>(op));
    }

    /** Invoke @p fn on every record, in use or not.

        @pre No operation of the kind is being started concurrently.
    */
    template<class Fn>
    void for_each(Fn fn)
    {
        cache_.for_each(fn);
    }

    /// Check whether no operation is with the kernel or waiting.
    bool idle() const noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(mutex_);
        return !busy_.load(std::memory_order_relaxed) && waiting_.empty();
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_LANE_HPP
