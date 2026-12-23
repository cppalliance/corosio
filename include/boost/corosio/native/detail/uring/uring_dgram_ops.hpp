//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_DGRAM_OPS_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_DGRAM_OPS_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <liburing.h>

#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/uring/uring_op_lane.hpp>
#include <boost/corosio/native/detail/coro_op_complete.hpp>
#include <boost/corosio/native/detail/speculative_state.hpp>
#include <boost/corosio/native/detail/uring/uring_socket_ops.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/capy/error.hpp>

#include <cstddef>
#include <cstdint>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace boost::corosio::detail {

/* Hand the lane on from a completed owner, and submit the op that
   takes it. Submitted before the owner's caller resumes, so the
   kernel is not left idle while that caller runs. A cancelled op is
   submitted too: linking it queues its cancel. */
template<class Op>
void
uring_lane_advance(Op& done) noexcept
{
    if (!done.lane_owner)
        return;
    done.lane->finish(
        [](Op& next) noexcept { uring_submit_op(*next.sched_, &next); });
}

/* Submit `op`, or queue it behind the op of its kind the kernel
   holds. Work for it is already counted. A queued op may complete
   and be freed on another thread at once, so it is not touched
   after being queued. */
template<class Op>
void
uring_lane_submit(Op& op) noexcept
{
    using claim = typename uring_op_lane<Op>::claim;
    switch (op.lane->claim_or_wait(op))
    {
    case claim::submit:
        uring_submit_op(*op.sched_, &op);
        break;
    // LCOV_EXCL_START: only a stop on another thread lands between
    // arming the op and queuing it.
    case claim::cancelled:
        op.sched_->post_deferred(&op);
        break;
    // LCOV_EXCL_STOP
    case claim::queued:
        break;
    }
}

/* Complete a waiting op cancelled by its stop token at once: the op
   ahead of it may never complete. */
template<class Op>
bool
uring_lane_withdraw(Op& op) noexcept
{
    if (!op.lane || !op.lane->withdraw(op))
        return false;
    op.sched_->post_deferred(&op);
    return true;
}

/** Datagram send op — connected and unconnected.

    Always uses `IORING_OP_SENDMSG`. In connected mode, `dest_len == 0`
    and `msg.msg_name == nullptr`. In unconnected mode, `dest_storage`
    holds the destination and `msg.msg_name` points at it.

    `iovec[uring_max_iov]` for scatter/gather: a single datagram
    can be assembled from N user buffers via `msg.msg_iov`.
*/
struct uring_dgram_send_op : uring_op
{
    iovec iovecs[uring_max_iov];
    int iovec_count = 0;
    msghdr msg{};
    sockaddr_storage dest_storage{};
    socklen_t dest_len                    = 0;
    int fd                                = -1;
    int msg_flags                         = 0;
    detail::speculative_state* spec_state = nullptr;

    /// The lane whose cache holds this record.
    uring_op_lane<uring_dgram_send_op>* lane = nullptr;

    /// True while this op holds its lane.
    bool lane_owner = false;

    uring_dgram_send_op() noexcept : uring_op(uring_handler_tag<&do_handler>{})
    {
    }

    void on_cancel() noexcept override
    {
        // Set before trying the queue: an initiator about to queue this
        // op checks the flag under the lane lock and refuses to queue it.
        cancelled.store(true, std::memory_order_seq_cst);
        if (!uring_lane_withdraw(*this))
            uring_op::on_cancel();
    }

    /** Reset and initialize with pre-built `iovec` entries. */
    void prepare_iov(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        iovec const* src_iov,
        int src_count,
        socklen_t dest_addr_len,
        sockaddr_storage const& dest_addr_storage,
        int flags,
        std::stop_token const& token) noexcept
    {
        cont        = std::move(awaiting);
        ex          = executor;
        ec_out      = ec;
        bytes_out   = bytes;
        fd          = file_descriptor;
        sched_      = scheduler;
        object_ref_ = std::move(impl);
        spec_state  = spec;
        res         = 0;
        msg_flags   = flags;

        iovec_count = src_count;
        for (int i = 0; i < src_count; ++i)
            iovecs[i] = src_iov[i];

        msg            = {};
        msg.msg_iov    = iovecs;
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
        if (dest_addr_len > 0)
        {
            dest_storage    = dest_addr_storage;
            dest_len        = dest_addr_len;
            msg.msg_name    = &dest_storage;
            msg.msg_namelen = dest_addr_len;
        }
        else
        {
            dest_len = 0;
        }
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_dgram_send_op*>(base);
        ::io_uring_prep_sendmsg(
            sqe, self->fd, &self->msg, self->msg_flags | MSG_NOSIGNAL);
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_dgram_send_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        // Datagram send: no EOF (a 0-byte send is success).
        decode_results(
            self->ec_out, self->bytes_out,
            self->cancelled.load(std::memory_order_acquire),
            self->res < 0 ? make_err(-self->res) : std::error_code{},
            /*is_read=*/false,
            self->res >= 0 ? static_cast<std::size_t>(self->res) : 0u,
            /*empty_buffer=*/false);

        if (self->res > 0 && self->spec_state)
        {
            // Kernel signalled readiness — restore speculation.
            self->spec_state->on_async_write_ready();
        }

        uring_lane_advance(*self);
        auto* lane = self->lane;
        coro_resume(self, [lane, self] { lane->release(*self); });
    }
};

/** Datagram receive op — connected and unconnected.

    Always uses `IORING_OP_RECVMSG`. In connected mode `msg.msg_name`
    is null. In unconnected mode `msg.msg_name` points at
    `source_storage` and the kernel writes the source address there.

    `res == 0` is success (zero-byte datagrams are valid), NOT EOF.

    The `source_writer` callback lets the concrete socket type
    translate `sockaddr_storage` into `endpoint*` or `local_endpoint*`
    without the op needing to know which family it is.
*/
struct uring_dgram_recv_op : uring_op
{
    iovec iovecs[uring_max_iov];
    int iovec_count = 0;
    msghdr msg{};
    sockaddr_storage source_storage{};
    int fd                                = -1;
    int msg_flags                         = 0;
    detail::speculative_state* spec_state = nullptr;

    /// Type-erased translator: writes source_storage into the user's
    /// endpoint output via concrete-class-specific conversion.
    void* source_writer_ctx = nullptr;
    void (*source_writer)(void*, sockaddr_storage const&, socklen_t) noexcept =
        nullptr;

    /// The lane whose cache holds this record.
    uring_op_lane<uring_dgram_recv_op>* lane = nullptr;

    /// True while this op holds its lane.
    bool lane_owner = false;

    uring_dgram_recv_op() noexcept : uring_op(uring_handler_tag<&do_handler>{})
    {
    }

    void on_cancel() noexcept override
    {
        // Set before trying the queue: an initiator about to queue this
        // op checks the flag under the lane lock and refuses to queue it.
        cancelled.store(true, std::memory_order_seq_cst);
        if (!uring_lane_withdraw(*this))
            uring_op::on_cancel();
    }

    /** Reset and initialize with pre-built `iovec` entries. */
    void prepare_iov(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        iovec const* src_iov,
        int src_count,
        void* source_ctx,
        void (*source_fn)(void*, sockaddr_storage const&, socklen_t) noexcept,
        int flags,
        std::stop_token const& token) noexcept
    {
        cont        = std::move(awaiting);
        ex          = executor;
        ec_out      = ec;
        bytes_out   = bytes;
        fd          = file_descriptor;
        sched_      = scheduler;
        object_ref_ = std::move(impl);
        spec_state  = spec;
        res         = 0;
        msg_flags   = flags;

        iovec_count = src_count;
        for (int i = 0; i < src_count; ++i)
            iovecs[i] = src_iov[i];

        msg            = {};
        msg.msg_iov    = iovecs;
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
        if (source_fn)
        {
            source_storage    = {};
            msg.msg_name      = &source_storage;
            msg.msg_namelen   = sizeof(source_storage);
            source_writer_ctx = source_ctx;
            source_writer     = source_fn;
        }
        else
        {
            source_writer_ctx = nullptr;
            source_writer     = nullptr;
        }
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_dgram_recv_op*>(base);
        ::io_uring_prep_recvmsg(sqe, self->fd, &self->msg, self->msg_flags);
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_dgram_recv_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        // Datagram recv: a 0-byte datagram is success, not EOF — is_read
        // stays false so the shared decode never maps it to end_of_file.
        decode_results(
            self->ec_out, self->bytes_out,
            self->cancelled.load(std::memory_order_acquire),
            self->res < 0 ? make_err(-self->res) : std::error_code{},
            /*is_read=*/false,
            self->res >= 0 ? static_cast<std::size_t>(self->res) : 0u,
            /*empty_buffer=*/false);

        if (self->res > 0 && self->spec_state)
        {
            // Kernel signalled readiness — restore speculation.
            self->spec_state->on_async_read_ready();
        }

        // Translate source storage into user's endpoint output (only on
        // success and only when the concrete socket type asked for it).
        if (self->source_writer && self->res >= 0 &&
            (self->res > 0 || !self->cancelled.load(std::memory_order_acquire)))
            self->source_writer(
                self->source_writer_ctx, self->source_storage,
                self->msg.msg_namelen);

        uring_lane_advance(*self);
        auto* lane = self->lane;
        coro_resume(self, [lane, self] { lane->release(*self); });
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_DGRAM_OPS_HPP
