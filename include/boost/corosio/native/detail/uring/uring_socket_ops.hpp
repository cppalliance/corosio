//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SOCKET_OPS_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SOCKET_OPS_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <liburing.h>

#include <boost/capy/buffers.hpp>
#include <boost/capy/error.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/native/detail/uring/uring_buffer.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>
#include <boost/corosio/native/detail/coro_op_complete.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/native_socket_base.hpp>
#include <boost/corosio/native/detail/speculative_state.hpp>

#include <atomic>
#include <coroutine>
#include <system_error>

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace boost::corosio::detail {

/** Read directly from a socket using a single flat buffer. */
inline ssize_t
uring_direct_read_one(int fd, void* data, std::size_t len) noexcept
{
    ssize_t n;
    do
    {
        n = ::recv(fd, data, len, 0);
    }
    while (n < 0 && errno == EINTR);
    return n;
}

/** Write directly to a socket using a single flat buffer. */
inline ssize_t
uring_direct_write_one(int fd, void const* data, std::size_t len) noexcept
{
    ssize_t n;
    do
    {
        n = ::send(fd, data, len, MSG_NOSIGNAL);
    }
    while (n < 0 && errno == EINTR);
    return n;
}

/** Read directly from a socket, retrying on `EINTR`.

    A single buffer uses `recv`, which skips the VFS layer and the
    iovec copy-in that `readv` pays on every call.

    @return The byte count, or -1 with `errno` set.
*/
inline ssize_t
uring_direct_read(int fd, iovec* iovecs, int count) noexcept
{
    ssize_t n;
    do
    {
        n = count == 1 ? ::recv(fd, iovecs[0].iov_base, iovecs[0].iov_len, 0)
                       : ::readv(fd, iovecs, count);
    }
    while (n < 0 && errno == EINTR);
    return n;
}

/** Write directly to a socket, retrying on `EINTR`.

    A single buffer uses `send`, which skips the msghdr and iovec
    copy-in that `sendmsg` pays on every call.

    @return The byte count, or -1 with `errno` set.
*/
inline ssize_t
uring_direct_write(int fd, iovec* iovecs, int count) noexcept
{
    ssize_t n;
    do
    {
        if (count == 1)
        {
            n = ::send(fd, iovecs[0].iov_base, iovecs[0].iov_len, MSG_NOSIGNAL);
        }
        else
        {
            msghdr msg{};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(count);
            n              = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
        }
    }
    while (n < 0 && errno == EINTR);
    return n;
}

using uring_endpoint_state = socket_endpoint_state;

/// Maximum scatter/gather segments per read/write/dgram op.
///
/// Bounded well below `IOV_MAX` (1024 on Linux) so each op's
/// `iovec[uring_max_iov]` lives inside the uring_op object on
/// the same allocation as the rest of its state. Plan 4's registered-
/// buffer work will revisit; until then 16 covers typical scatter use
/// cases (fragmented buffers from buffer_sequence) without bloating
/// per-op memory.
inline constexpr std::size_t uring_max_iov = 16;

/// Largest length passed to a single-buffer recv or send: the SQE
/// length is 32 bits, so a buffer of k * 4 GiB would otherwise reach
/// the kernel as 0 (a false EOF). The kernel transfers at most this
/// much per call anyway.
inline constexpr std::size_t uring_max_single_len = 0x7ffff000;

/** Fill an `iovec` array from a buffer sequence without type-punning.

    `buffer_param::copy_to` writes `capy::mutable_buffer` objects. Those
    cannot legally alias `iovec` storage: no `mutable_buffer` lives at
    that address, and `mutable_buffer` is not an implicit-lifetime type,
    so its lifetime cannot be started in place (which also rules out
    `std::start_lifetime_as_array`). We copy into a real `mutable_buffer`
    scratch array, then translate field by field into the caller's
    `iovec` array. Zero-size buffers are already skipped by `copy_to`.

    @param buffers The source buffer sequence.
    @param iovecs  Destination array, filled with the non-zero buffers.
    @return The number of `iovec` entries written.
*/
inline int
copy_to_iovec(
    buffer_param const& buffers, iovec (&iovecs)[uring_max_iov]) noexcept
{
    capy::mutable_buffer bufs[uring_max_iov];
    std::size_t const n = buffers.copy_to(bufs, uring_max_iov);
    for (std::size_t i = 0; i < n; ++i)
    {
        iovecs[i].iov_base = bufs[i].data();
        iovecs[i].iov_len  = bufs[i].size();
    }
    return static_cast<int>(n);
}

/** Resolve ec_out/bytes_out from a CQE result for a completed I/O op.

    Shared by read, write, and connect handlers. For reads, `res == 0`
    with a non-empty buffer means the peer closed the connection (EOF).

    @param self       The completed op.
    @param is_read    True if this is a receive/read operation.
    @param empty_buf  True if the submitted buffer was zero-length.
*/
inline void
uring_set_result(uring_op* self, bool is_read, bool empty_buf) noexcept
{
    decode_results(
        self->ec_out, self->bytes_out,
        self->cancelled.load(std::memory_order_acquire),
        self->res < 0 ? make_err(-self->res) : std::error_code{}, is_read,
        self->res >= 0 ? static_cast<std::size_t>(self->res) : 0u, empty_buf);
}

/** Scatter-gather read via `IORING_OP_READV`.

    @par Handler dispatch
    do_cqe captures `res`/`cqe_flags` and queues self into `local`;
    do_handler runs from the scheduler queue and resumes the coroutine.
*/
struct uring_read_op : uring_op
{
    iovec iovecs[uring_max_iov];
    int iovec_count                       = 0;
    int fd                                = -1;
    detail::speculative_state* spec_state = nullptr;

    uring_read_op() noexcept : uring_op(uring_handler_tag<&do_handler>{})
    {
        is_read = true;
    }

    /** Reset and initialize with an already-extracted single buffer. */
    void prepare_single(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        capy::mutable_buffer single,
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
        if (single.size() != 0)
        {
            iovecs[0].iov_base = single.data();
            iovecs[0].iov_len  = single.size();
            iovec_count        = 1;
            empty_buffer       = false;
        }
        else
        {
            iovec_count  = 0;
            empty_buffer = true;
        }
        start(token);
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
        iovec_count = src_count;
        for (int i = 0; i < src_count; ++i)
            iovecs[i] = src_iov[i];
        empty_buffer = (src_count == 0);
        start(token);
    }

    /** Reset and initialize for a new submission.

        Embedded ops are reused across calls; every mutable field the
        handler may read must be re-initialized here. `start(token)`
        also resets `cancelled`, `sqe_set`, and `stop_cb`.

        @pre This slot has no in-flight op (its prior op completed).
    */
    void prepare(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        buffer_param buffers,
        std::stop_token const& token) noexcept
    {
        cont         = std::move(awaiting);
        ex           = executor;
        ec_out       = ec;
        bytes_out    = bytes;
        fd           = file_descriptor;
        sched_       = scheduler;
        object_ref_  = std::move(impl);
        spec_state   = spec;
        res          = 0;
        iovec_count  = copy_to_iovec(buffers, iovecs);
        empty_buffer = (iovec_count == 0);
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_read_op*>(base);
        // Single-buffer fast path: IORING_OP_RECV with a flat
        // (buffer, length) skips the iovec-array indirection that
        // IORING_OP_READV pays. For multi-iovec scatter reads, fall
        // back to readv.
        if (self->iovec_count == 1)
        {
            ::io_uring_prep_recv(
                sqe, self->fd, self->iovecs[0].iov_base,
                (std::min)(self->iovecs[0].iov_len, uring_max_single_len), 0);
        }
        else
        {
            ::io_uring_prep_readv(
                sqe, self->fd, self->iovecs, self->iovec_count, 0);
        }
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_read_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        uring_set_result(self, true, self->empty_buffer);

        if (self->res > 0 && self->spec_state)
        {
            // Kernel signalled readiness — restore speculation.
            self->spec_state->on_async_read_ready();
        }

        coro_resume(self);
        // suicide drops here; may destroy impl + self.
    }
};

/** Scatter-gather write via `IORING_OP_SENDMSG` with `MSG_NOSIGNAL`.

    `MSG_NOSIGNAL` prevents `SIGPIPE` when the peer has closed the
    connection; the error is surfaced as `EPIPE` instead.
*/
struct uring_write_op : uring_op
{
    iovec iovecs[uring_max_iov];
    int iovec_count = 0;
    int fd          = -1;
    msghdr msg{};
    detail::speculative_state* spec_state = nullptr;

    uring_write_op() noexcept : uring_op(uring_handler_tag<&do_handler>{}) {}

    /** Reset and initialize with an already-extracted single buffer. */
    void prepare_single(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        capy::mutable_buffer single,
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
        if (single.size() != 0)
        {
            iovecs[0].iov_base = single.data();
            iovecs[0].iov_len  = single.size();
            iovec_count        = 1;
            empty_buffer       = false;
        }
        else
        {
            iovec_count  = 0;
            empty_buffer = true;
        }
        start(token);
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
        iovec_count = src_count;
        for (int i = 0; i < src_count; ++i)
            iovecs[i] = src_iov[i];
        empty_buffer = (src_count == 0);
        if (src_count > 1)
        {
            msg            = {};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(src_count);
        }
        start(token);
    }

    /** Reset and initialize for a new submission. See uring_read_op::prepare. */
    void prepare(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        std::size_t* bytes,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        detail::speculative_state* spec,
        buffer_param buffers,
        std::stop_token const& token) noexcept
    {
        cont         = std::move(awaiting);
        ex           = executor;
        ec_out       = ec;
        bytes_out    = bytes;
        fd           = file_descriptor;
        sched_       = scheduler;
        object_ref_  = std::move(impl);
        spec_state   = spec;
        res          = 0;
        iovec_count  = copy_to_iovec(buffers, iovecs);
        empty_buffer = (iovec_count == 0);
        if (iovec_count > 1)
        {
            msg            = {};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
        }
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_write_op*>(base);
        // Single-buffer fast path: IORING_OP_SEND with MSG_NOSIGNAL
        // skips the msghdr indirection that IORING_OP_SENDMSG pays.
        // For multi-iovec scatter writes, fall back to sendmsg.
        if (self->iovec_count == 1)
        {
            ::io_uring_prep_send(
                sqe, self->fd, self->iovecs[0].iov_base,
                (std::min)(self->iovecs[0].iov_len, uring_max_single_len),
                MSG_NOSIGNAL);
        }
        else
        {
            ::io_uring_prep_sendmsg(sqe, self->fd, &self->msg, MSG_NOSIGNAL);
        }
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_write_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        uring_set_result(self, false, self->empty_buffer);

        if (self->res > 0 && self->spec_state)
        {
            // Kernel signalled readiness — restore speculation.
            self->spec_state->on_async_write_ready();
        }

        coro_resume(self);
    }
};

/** Non-blocking connect via `IORING_OP_CONNECT`.

    Negative `res` is the connect error; zero means success.
    `remote_endpoint_out` is written only on success so a failed
    connect does not corrupt the socket's cached remote endpoint.
*/
struct uring_connect_op : uring_op
{
    sockaddr_storage addr{};
    socklen_t addrlen = 0;
    int fd            = -1;
    endpoint target_endpoint{};
    endpoint* remote_endpoint_out = nullptr;
    endpoint* local_endpoint_out  = nullptr;
    // Set instead of `local_endpoint_out` by a socket that fetches its
    // local endpoint on demand, sparing each connect a `getsockname`.
    std::atomic<uring_endpoint_state>* local_state_out = nullptr;

    uring_connect_op() noexcept : uring_op(uring_handler_tag<&do_handler>{}) {}

    /** Reset and initialize for a new submission.

        The caller must fill `addr` and `addrlen` before calling this
        (typically via `to_sockaddr(ep, family, conn_.addr)` which
        returns the addrlen) — `to_sockaddr` is the family-aware
        helper and requires the socket family which is known to the
        caller, not the op.
    */
    void prepare(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        endpoint target,
        endpoint* remote_out,
        endpoint* local_out,
        std::stop_token const& token) noexcept
    {
        cont                = std::move(awaiting);
        ex                  = executor;
        ec_out              = ec;
        bytes_out           = nullptr;
        fd                  = file_descriptor;
        sched_              = scheduler;
        object_ref_         = std::move(impl);
        res                 = 0;
        target_endpoint     = target;
        remote_endpoint_out = remote_out;
        local_endpoint_out  = local_out;
        // addr / addrlen are pre-filled by the caller.
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_connect_op*>(base);
        ::io_uring_prep_connect(
            sqe, self->fd, reinterpret_cast<sockaddr const*>(&self->addr),
            self->addrlen);
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_connect_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        uring_set_result(self, false, false);

        // Write endpoints only on success; a close cancels the op.
        if (self->res >= 0 &&
            !self->cancelled.load(std::memory_order_acquire))
        {
            if (self->remote_endpoint_out)
                *self->remote_endpoint_out = self->target_endpoint;
            if (self->local_state_out)
                self->local_state_out->store(
                    uring_endpoint_state::lazy_pending,
                    std::memory_order_release);
            if (self->local_endpoint_out && self->fd >= 0)
            {
                sockaddr_storage local{};
                socklen_t len = sizeof(local);
                if (::getsockname(
                        self->fd, reinterpret_cast<sockaddr*>(&local), &len) ==
                    0)
                    *self->local_endpoint_out = sockaddr_to_endpoint(local);
            }
        }

        coro_resume(self);
    }
};

/** Prepare @p sqe for @p op and count it in flight.

    @pre The caller holds the ring mutex.

    @return True when this submitter must post the scheduler's
        `submit_sqes_op` to flush the batch.
*/
template<class Op>
inline bool
uring_link_sqe(uring_scheduler& sched, Op* op, ::io_uring_sqe* sqe) noexcept
{
    Op::do_prep(op, sqe);
    ::io_uring_sqe_set_data(sqe, static_cast<uring_op*>(op));
    // Count this op against the in-flight gate in do_one: it
    // expects exactly one F_MORE-less CQE per submitted SQE
    // (multishot ops decrement only on the terminal CQE).
    sched.inflight_inc();
    // Paired with uring_op::on_cancel when a stop_callback is armed:
    // of a stop and this link, the later one sees the other and queues
    // the cancel. Without stop_cb, on_cancel cannot fire concurrently.
    if (op->stop_cb)
    {
        op->sqe_set.store(true, std::memory_order_seq_cst);
        if (op->cancelled.load(std::memory_order_seq_cst))
            sched.cancel_op_locked(op);
    }
    else
    {
        op->sqe_set.store(true, std::memory_order_release);
    }
    // First submitter in a batch wins the CAS and will post
    // submit_sqes_op; others piggyback on the same flush.
    return !sched.submit_op_posted_exchange(true);
}

/** Submit an `uring_op` a `work_started()` already paid for.

    Acquires the ring mutex, prepares the SQE, and (under the same
    mutex) CAS-sets `submit_op_posted_`. The first submitter of a
    batch wins the CAS and posts the scheduler's `submit_sqes_op`,
    which later flushes all queued SQEs in a single
    `io_uring_submit_and_get_events` call and drains any ready CQEs.
    Subsequent submitters in the same batch piggyback — their SQEs
    sit in the user-space SQ ring until that op dispatches.

    On SQ-ring exhaustion (after one flush retry), completes the op
    with `EAGAIN` and queues it so its handler dispatches on the next
    `do_one` cycle, exactly as if the kernel had returned that error.

    @pre A `work_started()` backs this op, so the `work_finished()` the
        scheduler spends on everything it dispatches is owed.

    @par Exception Safety
    Nothrow.

    @param sched The scheduler owning the ring.
    @param op The operation to submit.

    @see uring_try_submit_op_if
*/
template<class Op>
inline void
uring_submit_op(uring_scheduler& sched, Op* op) noexcept
{
    typename uring_scheduler::lock_type ring_lock(sched.ring_mutex());

    ::io_uring_sqe* sqe = sched.acquire_sqe();
    if (!sqe)
    {
        op->res = -EAGAIN;
        sched.post_deferred(op);
        return;
    }

    // Posted under the ring lock: once it is released, the scheduler
    // can complete this op and, if it belongs to another context,
    // finish and be destroyed. Flush is deferred to submit_sqes_op;
    // post() owns the wake.
    if (uring_link_sqe(sched, op, sqe))
        sched.post(&sched.submit_op_ref());
}

/// Outcome of @ref uring_try_submit_op_if.
enum class uring_guarded_submit
{
    /// The SQE was prepared and will be flushed with the batch.
    submitted,
    /// `admit` declined; nothing was prepared.
    refused,
    /// `admit` accepted but the SQ stayed full after one flush.
    sq_full
};

/** Submit an op if @p admit allows it.

    `admit` runs under the ring mutex before an SQE is taken. A cancel
    flushed under that mutex (`flush_after_cancel`) therefore either
    runs before the check, which then sees the owner's closing state,
    or follows this op's SQE in the submission queue and cancels it.

    A full SQ is reported to the caller rather than queued as the op's
    completion; a caller whose op a `work_started()` backs posts it.

    @param sched The scheduler owning the ring.
    @param op The operation to submit.
    @param admit Called as `admit()` under the ring mutex; returns
        whether to submit. May take a lock ordered after the ring
        mutex. On `sq_full` it has already returned true, so the caller
        undoes whatever it recorded.

    @return What happened to the op.
*/
template<class Op, class Admit>
[[nodiscard]] uring_guarded_submit
uring_try_submit_op_if(uring_scheduler& sched, Op* op, Admit admit) noexcept
{
    {
        typename uring_scheduler::lock_type ring_lock(sched.ring_mutex());
        if (!admit())
            return uring_guarded_submit::refused;

        ::io_uring_sqe* sqe = sched.acquire_sqe();
        if (!sqe)
        {
            op->res = -EAGAIN;
            return uring_guarded_submit::sq_full;
        }
        // Posted under the ring lock, as in uring_submit_op.
        if (uring_link_sqe(sched, op, sqe))
            sched.post(&sched.submit_op_ref());
    }
    return uring_guarded_submit::submitted;
}

/** Readiness wait via `IORING_OP_POLL_ADD`.

    Used to implement the `wait()` virtual for socket and acceptor
    implementations. The op submits a one-shot poll on `fd` for the
    requested set of poll flags (POLLIN / POLLOUT / POLLPRI|POLLERR|
    POLLHUP) and reports completion without transferring any data.

    The CQE's `res` carries the actual revents, but we surface only
    success/cancel/error on `*ec_out` — callers of `wait()` just need
    a readiness signal, not the specific event mask.
*/
struct uring_wait_op : uring_op
{
    int fd         = -1;
    int poll_flags = 0;

    uring_wait_op() noexcept : uring_op(uring_handler_tag<&do_handler>{}) {}

    /** Reset and initialize for a new submission. */
    void prepare(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        int flags,
        std::stop_token const& token) noexcept
    {
        cont        = std::move(awaiting);
        ex          = executor;
        ec_out      = ec;
        bytes_out   = nullptr;
        fd          = file_descriptor;
        sched_      = scheduler;
        object_ref_ = std::move(impl);
        poll_flags  = flags;
        res         = 0;
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_wait_op*>(base);
        ::io_uring_prep_poll_add(sqe, self->fd, self->poll_flags);
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_wait_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        // A wait reports readiness, as on the reactors: POLLERR and
        // POLLHUP mean the next operation will not block, and that
        // operation names the condition. Reading SO_ERROR here would
        // clear it, turning a reset into a clean EOF for the read that
        // follows. Only a descriptor closed under the poll (POLLNVAL)
        // fails the wait.
        //
        // wait(error) on a non-socket (pipe, chardev, ...) has no next
        // operation to name the hangup, so it reports EIO. SO_TYPE tells
        // the two apart without consuming anything.
        std::error_code ec{};
        if (self->res < 0)
        {
            ec = make_err(-self->res);
        }
        else if (self->res & POLLNVAL)
        {
            ec = make_err(EBADF);
        }
        else if (
            (self->poll_flags & (POLLIN | POLLOUT)) == 0 &&
            (self->res & (POLLERR | POLLHUP)) &&
            !self->cancelled.load(std::memory_order_acquire))
        {
            // Not after a close: the number may name another file now.
            int type      = 0;
            socklen_t len = sizeof(type);
            if (::getsockopt(self->fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0)
                ec = make_err(errno == ENOTSOCK ? EIO : errno);
        }

        // Wait reports only success/cancel/error — no bytes, no EOF.
        decode_results(
            self->ec_out, /*bytes_out=*/nullptr,
            self->cancelled.load(std::memory_order_acquire), ec,
            /*is_read=*/false, /*bytes=*/0, /*empty_buffer=*/false);

        coro_resume(self);
    }
};

/** The readiness waits of an object, one per direction.

    Each direction has its own op, so waits of different directions
    are in flight together.
*/
struct uring_wait_slots
{
    uring_wait_op rd;
    uring_wait_op wr;
    uring_wait_op er;

    /** Prepare the wait of direction `w` and count its work.

        @return The op, to submit with @ref uring_submit_wait.
    */
    uring_wait_op& prepare(
        wait_type w,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::error_code* ec,
        int fd,
        uring_scheduler* sched,
        detail::object_ref impl,
        std::stop_token const& token) noexcept
    {
        uring_wait_op* op = &er;
        int flags         = POLLPRI | POLLERR | POLLHUP;
        if (w == wait_type::read)
        {
            op    = &rd;
            flags = POLLIN;
        }
        else if (w == wait_type::write)
        {
            op    = &wr;
            flags = POLLOUT;
        }
        op->prepare(
            std::move(cont), ex, ec, fd, sched, std::move(impl), flags, token);
        sched->work_started_for_io();
        return *op;
    }

    /// Flag every wait cancelled, so one that completes after a close
    /// reports the cancel rather than readiness of a reused number.
    void request_cancel() noexcept
    {
        rd.request_cancel();
        wr.request_cancel();
        er.request_cancel();
    }

    /// Return true if no wait holds a stop callback.
    bool quiescent() const noexcept
    {
        return !rd.stop_cb && !wr.stop_cb && !er.stop_cb;
    }
};

/// Submit a prepared wait, or complete it at once if already cancelled.
inline std::coroutine_handle<>
uring_submit_wait(uring_scheduler& sched, uring_wait_op& op) noexcept
{
    if (op.cancelled.load(std::memory_order_acquire))
        sched.post_deferred(&op);
    else
        uring_submit_op(sched, &op);
    return std::noop_coroutine();
}

/** Non-blocking connect for Unix domain sockets via `IORING_OP_CONNECT`.

    Like `uring_connect_op` but stores `local_endpoint` for the target
    and out-pointers, since `sockaddr_to_local_endpoint` returns
    `local_endpoint`, not `endpoint`.
*/
struct uring_local_connect_op : uring_op
{
    sockaddr_storage addr{};
    socklen_t addrlen = 0;
    int fd            = -1;
    corosio::local_endpoint target_endpoint{};
    corosio::local_endpoint* remote_endpoint_out = nullptr;
    corosio::local_endpoint* local_endpoint_out  = nullptr;
    std::atomic<uring_endpoint_state>* local_state_out = nullptr;

    uring_local_connect_op() noexcept
        : uring_op(uring_handler_tag<&do_handler>{})
    {
    }

    /** Reset and initialize for a new submission.

        Caller pre-fills `addr` and `addrlen` (see uring_connect_op::prepare).
    */
    void prepare(
        capy::coro_chain&& awaiting,
        capy::executor_ref executor,
        std::error_code* ec,
        int file_descriptor,
        uring_scheduler* scheduler,
        detail::object_ref impl,
        corosio::local_endpoint target,
        corosio::local_endpoint* remote_out,
        corosio::local_endpoint* local_out,
        std::stop_token const& token) noexcept
    {
        cont                = std::move(awaiting);
        ex                  = executor;
        ec_out              = ec;
        bytes_out           = nullptr;
        fd                  = file_descriptor;
        sched_              = scheduler;
        object_ref_         = std::move(impl);
        res                 = 0;
        target_endpoint     = target;
        remote_endpoint_out = remote_out;
        local_endpoint_out  = local_out;
        start(token);
    }

    static void do_prep(uring_op* base, ::io_uring_sqe* sqe) noexcept
    {
        auto* self = static_cast<uring_local_connect_op*>(base);
        ::io_uring_prep_connect(
            sqe, self->fd, reinterpret_cast<sockaddr const*>(&self->addr),
            self->addrlen);
    }

    static void do_handler(
        void* owner,
        scheduler_op* base,
        std::uint32_t /*bytes*/,
        std::uint32_t /*error*/) noexcept
    {
        auto* self = static_cast<uring_local_connect_op*>(base);
        if (coro_drain_if_shutdown(owner, self))
            return;

        uring_set_result(self, false, false);

        // Write endpoints only on success; a close cancels the op.
        if (self->res >= 0 &&
            !self->cancelled.load(std::memory_order_acquire))
        {
            if (self->remote_endpoint_out)
                *self->remote_endpoint_out = self->target_endpoint;
            if (self->local_state_out)
                self->local_state_out->store(
                    uring_endpoint_state::lazy_pending,
                    std::memory_order_release);
            if (self->local_endpoint_out && self->fd >= 0)
            {
                sockaddr_storage local{};
                socklen_t len = sizeof(local);
                if (::getsockname(
                        self->fd, reinterpret_cast<sockaddr*>(&local), &len) ==
                    0)
                    *self->local_endpoint_out =
                        sockaddr_to_local_endpoint(local, len);
            }
        }

        coro_resume(self);
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SOCKET_OPS_HPP
