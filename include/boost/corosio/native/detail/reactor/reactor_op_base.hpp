//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_OP_BASE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_OP_BASE_HPP

#include <boost/corosio/native/detail/coro_op.hpp>

#include <atomic>
#include <cstddef>

namespace boost::corosio::detail {

/** Non-template base for reactor operations.

    Adds the reactor-specific result model (the recorded errno + bytes and
    the perform_io() readiness re-run) on top of coro_op, the shared op
    envelope (coroutine handle, executor, output pointers, stop_token wiring,
    cancelled flag, object_ref_ keepalive) common to every backend.

    Kept as a non-template layer so reactor_descriptor_state and the
    scheduler hot paths can touch op state without knowing the concrete
    socket/acceptor types.

    @see coro_op, reactor_op
*/
struct reactor_op_base : coro_op
{
    /// Errno from the last I/O attempt.
    int errn = 0;

    /// Bytes transferred on success.
    std::size_t bytes_transferred = 0;

    // cancelled, object_ref_, and request_cancel() are inherited from coro_op.

    /// Record the result of an I/O attempt.
    void complete(int err, std::size_t bytes) noexcept
    {
        errn              = err;
        bytes_transferred = bytes;
    }

    /// Perform the I/O syscall (implemented by concrete op types).
    virtual void perform_io() noexcept = 0;

    /// Destroy without invoking: the drained op abandons the coroutine
    /// it holds.
    void destroy() override
    {
        destroy_awaiting();
    }
};

/** A FIFO of reactor operations parked on one descriptor slot.

    Links through the `scheduler_op` queue hook, which a reactor op
    never uses otherwise: the reactor schedulers queue completions
    through the `work_node` link.

    Mutated under the descriptor mutex. `maybe_nonempty` may be read
    without it.
*/
class reactor_op_queue
{
    intrusive_queue<scheduler_op> q_;
    std::atomic<bool> nonempty_{false};

    void update() noexcept
    {
        nonempty_.store(!q_.empty(), std::memory_order_relaxed);
    }

public:
    /// Return true if no operation is parked.
    bool empty() const noexcept
    {
        return q_.empty();
    }

    /** Check, without the descriptor mutex, whether an operation may
        be parked.

        Exact for the thread that parks and completes operations on a
        single-threaded context. Otherwise it may be stale, and a
        caller that acts on it rechecks `empty` under the mutex.
    */
    bool maybe_nonempty() const noexcept
    {
        return nonempty_.load(std::memory_order_relaxed);
    }

    /// Return the oldest parked operation, or `nullptr`.
    reactor_op_base* front() const noexcept
    {
        return static_cast<reactor_op_base*>(q_.front());
    }

    /// Park @p op behind the others.
    void push(reactor_op_base* op) noexcept
    {
        BOOST_COROSIO_ASSERT(!q_.contains(op));
        q_.push(op);
        nonempty_.store(true, std::memory_order_relaxed);
    }

    /// Unpark and return the oldest operation, or `nullptr`.
    reactor_op_base* pop() noexcept
    {
        auto* op = static_cast<reactor_op_base*>(q_.pop());
        update();
        return op;
    }

    /// Unpark @p op, returning false if it was not parked here.
    bool remove(reactor_op_base* op) noexcept
    {
        bool const removed = q_.remove(op);
        update();
        return removed;
    }

    /// Move every operation of @p other behind these.
    void splice(reactor_op_queue& other) noexcept
    {
        q_.splice(other.q_);
        update();
        other.update();
    }

    /// Forget every operation without touching them.
    void clear() noexcept
    {
        q_.clear();
        update();
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_OP_BASE_HPP
