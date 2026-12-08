//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/native/detail/coro_op.hpp>
#include <boost/capy/ex/coro_chain.hpp>

// Forward declare to avoid circular include with uring_scheduler.hpp.
namespace boost::corosio::detail {
class uring_scheduler;
} // namespace boost::corosio::detail

#include <atomic>

#include <liburing.h>

namespace boost::corosio::detail {

/// Compile-time tag binding a static completion handler directly to `work_node::resume`.
template<scheduler_op::func_type Fn>
struct uring_handler_tag
{};

template<scheduler_op::func_type Fn>
void
do_uring_handler_resume(capy::work_node* p)
{
    auto* op = static_cast<scheduler_op*>(p);
    Fn(op, op, 0, 0);
}

/** io_uring operation: the shared proactor op envelope plus the
    io_uring-specific completion plumbing.

    `coro_op` supplies the fields common to both proactor backends
    (coroutine handle, executor, output pointers, stop_token wiring,
    object_ref_ keepalive). This type adds the CQE result (`res`),
    the ring-cancel visibility flag (`sqe_set`), and an optional CQE
    hook (`cqe_func`) for multishot or custom CQE handlers; standard
    one-shot operations leave `cqe_func` null so `process_completions`
    stores `res` and queues the op inline.
*/
struct uring_op : coro_op
{
    /// CQE-side dispatcher type for multishot or custom CQE ops.
    using cqe_func_type = void (*)(
        uring_op*, int res, unsigned flags, capy::work_queue& local) noexcept;

    static void do_uring_resume(capy::work_node* p)
    {
        auto* op = static_cast<uring_op*>(p);
        op->func_(op, op, 0, 0);
    }

    explicit uring_op(
        func_type post_func, cqe_func_type cqe_fn = nullptr) noexcept
        : coro_op(post_func)
        , cqe_func(cqe_fn)
    {
        this->work_node::resume = &do_uring_resume;
    }

    template<func_type Fn>
    explicit uring_op(
        uring_handler_tag<Fn>, cqe_func_type cqe_fn = nullptr) noexcept
        : coro_op(Fn)
        , cqe_func(cqe_fn)
    {
        this->work_node::resume = &do_uring_handler_resume<Fn>;
    }

    template<func_type Fn>
    void bind_handler() noexcept
    {
        this->func_             = Fn;
        this->work_node::resume = &do_uring_handler_resume<Fn>;
    }

    int res = 0;
    /// True after `io_uring_sqe_set_data` has linked an SQE to this op.
    /// Until then, on_cancel() has nothing for the kernel to find.
    std::atomic<bool> sqe_set{false};
    cqe_func_type cqe_func = nullptr;

    /// Scheduler reference for submitting cancel SQEs on stop_token.
    uring_scheduler* sched_ = nullptr;

    /// Used by internal ops routed through `do_internal_work_resume`.
    void operator()() override
    {
        complete(this, 0, 0);
    }

    /// Arm the stop-token callback. Must be called before the SQE submits.
    /// Extends coro_op::start to also clear the ring-cancel flag.
    void start(std::stop_token const& token)
    {
        sqe_set.store(false, std::memory_order_relaxed);
        coro_op::start(token);
    }

    /// io_uring cancellation: record the request and, if an SQE was already
    /// linked, ask the kernel to cancel it by user_data.
    void on_cancel() noexcept override;
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_OP_HPP
