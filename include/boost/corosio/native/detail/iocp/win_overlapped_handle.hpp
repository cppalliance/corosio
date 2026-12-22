//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_OVERLAPPED_HANDLE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_OVERLAPPED_HANDLE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/corosio/native/detail/coro_op_complete.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_dissociate.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/native/detail/iocp/win_skip_on_success.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/results.hpp>

#include <algorithm>
#include <atomic>
#include <coroutine>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <tuple>
#include <utility>

/* The overlapped-handle core shared by stream_file, random_access_file,
   win_stream_handle and win_random_access_handle.

   Two op models sit on one handle base. The slot model embeds one read
   and one write op (one of each in flight) and either tracks a file
   position or submits at offset 0. The concurrent model takes an op
   per call from a per-handle free list, so any number of positional
   ops can be in flight and steady state allocates nothing.

   Each front embeds its handle core in the pooled implementation the
   service recycles. Ops hold a reference on that implementation until
   their last packet drains, which can outlive the I/O object.
*/

namespace boost::corosio::detail {

/** Map a handle completion code to what decode_results expects.

    On reads, end of data (`ERROR_HANDLE_EOF`, `ERROR_BROKEN_PIPE`
    once a pipe's writer is gone, or `ERROR_PIPE_NOT_CONNECTED` after
    the server disconnects) becomes zero, so a zero-byte read
    decodes as eof, and `ERROR_MORE_DATA` (a partial message on a
    message-mode pipe) becomes a successful partial read. Socket ops
    never pass through here: on a datagram socket `ERROR_MORE_DATA`
    means truncation, which is an error.
*/
inline DWORD
normalize_handle_error(DWORD err, bool is_read) noexcept
{
    if (is_read &&
        (err == ERROR_HANDLE_EOF || err == ERROR_BROKEN_PIPE ||
         err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_MORE_DATA))
        return 0;
    return err;
}

class win_handle_base;

/// An overlapped read or write on an adopted handle.
struct handle_io_op : overlapped_op
{
    win_handle_base* owner = nullptr;

    explicit handle_io_op(func_type f) noexcept;
    static void do_cancel_impl(overlapped_op* base) noexcept;
};

/** State shared by every overlapped handle front.

    Embedded in the implementation named by `io`, whose reference the
    in-flight ops hold.
*/
class win_handle_base
{
public:
    win_handle_base(
        win_scheduler& sched, io_object::implementation& io) noexcept
        : sched_(sched)
        , io_(io)
    {
    }

    win_handle_base(win_handle_base const&)            = delete;
    win_handle_base& operator=(win_handle_base const&) = delete;

    HANDLE native_handle() const noexcept
    {
        std::lock_guard<win_mutex> lock(handle_mutex_);
        return handle_;
    }

    bool is_open() const noexcept
    {
        std::lock_guard<win_mutex> lock(handle_mutex_);
        return handle_ != INVALID_HANDLE_VALUE;
    }

    /// Close the handle; pending ops complete with ERROR_OPERATION_ABORTED.
    void close_handle() noexcept
    {
        std::lock_guard<win_mutex> lock(handle_mutex_);
        if (handle_ != INVALID_HANDLE_VALUE)
        {
            ::CancelIoEx(handle_, nullptr);
            ::CloseHandle(handle_);
            handle_          = INVALID_HANDLE_VALUE;
            skip_on_success_ = false;
        }
    }

    /** Take a handle this context opened, setting skip-on-success
        mode if the context wants it.

        @param h An overlapped handle registered with the port.
    */
    void set_opened_handle(HANDLE h) noexcept
    {
        handle_ = h;
        skip_on_success_ =
            sched_.skip_on_success() && enable_skip_on_success(h);
    }

    /// Cancel an overlapped operation (or all if @p op is null) under handle_mutex_.
    void cancel_op(OVERLAPPED* op) noexcept
    {
        std::lock_guard<win_mutex> lock(handle_mutex_);
        if (handle_ != INVALID_HANDLE_VALUE)
            ::CancelIoEx(handle_, op);
    }

protected:
    /** Validate @p h and register it with this context's port.

        The object is closed; the public `assign()` rejects an open one.
    */
    std::error_code check_and_register(HANDLE h, handle_kind kind) noexcept
    {
        if (auto ec = validate_overlapped_handle(h, kind))
            return ec;
        if (!::CreateIoCompletionPort(
                h, static_cast<HANDLE>(sched_.native_handle()), key_io, 0))
        {
            DWORD const err = ::GetLastError();
            // Already bound to another port. Mapped here because the
            // system_category -> errc mapping of 87 differs by toolchain.
            if (err == ERROR_INVALID_PARAMETER)
                return std::make_error_code(std::errc::invalid_argument);
            return iocp_make_err(err, /*accept_path=*/false);
        }
        // An adopted handle keeps the mode it came with.
        skip_on_success_ = has_skip_on_success(h);
        return {};
    }

    /** Unbind the handle from the port and give it up.

        Called after the ops were cancelled. Returns an error, leaving
        the object holding the handle, when an op is still in flight or
        Windows refuses the detach: detaching under a queued completion
        would lose it or deliver it to the next adopter's port.

        @param idle True when no op of this handle is in flight.
    */
    capy::results<HANDLE> detach_or_error(bool idle) noexcept
    {
        std::lock_guard<win_mutex> lock(handle_mutex_);
        if (!idle)
            return {
                std::make_error_code(std::errc::device_or_resource_busy),
                INVALID_HANDLE_VALUE};
        if (!dissociate_from_iocp(handle_))
            return {
                std::make_error_code(std::errc::operation_not_supported),
                INVALID_HANDLE_VALUE};
        skip_on_success_ = false;
        return {
            std::error_code{}, std::exchange(handle_, INVALID_HANDLE_VALUE)};
    }

    /** Issue ReadFile/WriteFile for an op the caller has set up.

        The caller has filled `h`, `ex`, `ec_out`, `bytes_out`,
        `is_read`, `owner` and `object_ref_`, called `start(token)` and
        `work_started()`.

        @return The coroutine to resume, or `std::noop_coroutine()`.
    */
    template<class Op>
    std::coroutine_handle<>
    start_io(Op& op, std::uint64_t offset, buffer_param param) noexcept
    {
        // Closed-object contract: bad_file_descriptor without the kernel.
        if (handle_ == INVALID_HANDLE_VALUE)
        {
            sched_.on_completion(&op, ERROR_INVALID_HANDLE, 0);
            return std::noop_coroutine();
        }

        // ReadFile/WriteFile take a single contiguous buffer; unroll at
        // most 1 non-empty buffer descriptor rather than a 16-element array.
        capy::mutable_buffer buf;
        auto const count = param.copy_to(&buf, 1);
        if (count == 0)
        {
            op.empty_buffer = true;
            sched_.on_completion(&op, 0, 0);
            return std::noop_coroutine();
        }

        void* const ptr = buf.data();
        DWORD const len = static_cast<DWORD>(
            (std::min)(buf.size(), std::size_t(0x7fffffff)));
        op.Offset     = static_cast<DWORD>(offset & 0xFFFFFFFF);
        op.OffsetHigh = static_cast<DWORD>(offset >> 32);

        BOOL const ok = op.is_read
            ? ::ReadFile(handle_, ptr, len, nullptr, &op)
            : ::WriteFile(handle_, ptr, len, nullptr, &op);
        if (ok && skip_on_success_)
            return sched_.complete_now(op, op.sync_bytes());

        DWORD const err = ok ? 0 : ::GetLastError();

        // ERROR_MORE_DATA completed a partial message and still queues
        // a packet, so it joins the pending path. It is a warning, not
        // a success, so skip-on-success mode queues it too.
        if (err != 0 && err != ERROR_IO_PENDING && err != ERROR_MORE_DATA)
        {
            sched_.on_completion(&op, err, 0);
            return std::noop_coroutine();
        }

        // Re-check cancellation now that the kernel I/O is issued. This
        // must precede on_pending: once it runs, another thread may
        // dispatch (and for concurrent ops delete) the op, so neither the
        // op nor this may be touched afterwards. Dispatch cannot happen
        // before on_pending, and a cancel arriving after this check
        // reaches the issued I/O through do_cancel_impl's own CancelIoEx.
        if (op.cancelled.load(std::memory_order_acquire))
            ::CancelIoEx(handle_, &op);

        sched_.on_pending(&op);
        return std::noop_coroutine();
    }

    win_scheduler& sched_;
    io_object::implementation& io_;
    mutable win_mutex handle_mutex_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    // The handle queues no packet for an operation that succeeds at once.
    bool skip_on_success_ = false;
};

inline handle_io_op::handle_io_op(func_type f) noexcept : overlapped_op(f)
{
    cancel_func_ = &do_cancel_impl;
}

inline void
handle_io_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<handle_io_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    if (op->owner)
        op->owner->cancel_op(op);
}

/** One read and one write in flight: stream_file, win_stream_handle. */
class win_slot_handle : public win_handle_base
{
public:
    win_slot_handle(
        win_scheduler& sched,
        io_object::implementation& io,
        bool track_offset) noexcept
        : win_handle_base(sched, io)
        , track_offset_(track_offset)
    {
    }

    std::coroutine_handle<> read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return start(
            rd_, true, std::move(cont), ex, param, std::move(token), ec,
            bytes_out);
    }

    std::coroutine_handle<> write_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return start(
            wr_, false, std::move(cont), ex, param, std::move(token), ec,
            bytes_out);
    }

    void cancel() noexcept
    {
        cancel_op(nullptr);
        rd_.request_cancel();
        wr_.request_cancel();
    }

    std::error_code assign(native_handle_type nh, handle_kind kind) noexcept
    {
        HANDLE h = reinterpret_cast<HANDLE>(nh);
        if (auto ec = check_and_register(h, kind))
            return ec;
        // I/O is positional, so a file continues from the handle's
        // position rather than overwrite what precedes it.
        LARGE_INTEGER pos{};
        if (!track_offset_ ||
            !::SetFilePointerEx(h, LARGE_INTEGER{}, &pos, FILE_CURRENT) ||
            pos.QuadPart < 0)
            pos.QuadPart = 0;
        generation_.fetch_add(1, std::memory_order_acq_rel);
        handle_ = h;
        offset_.store(
            static_cast<std::uint64_t>(pos.QuadPart),
            std::memory_order_release);
        return {};
    }

    capy::results<native_handle_type> release() noexcept
    {
        // A release that fails still aborts the in-flight I/O, and a
        // retry once it drains succeeds.
        rd_.request_cancel();
        wr_.request_cancel();
        ::CancelIoEx(handle_, nullptr);
        bool const idle = !rd_.in_flight.load(std::memory_order_acquire) &&
            !wr_.in_flight.load(std::memory_order_acquire);
        auto [ec, h] = detach_or_error(idle);
        if (ec)
            return {ec, invalid_native_handle};
        generation_.fetch_add(1, std::memory_order_acq_rel);
        // Hand the file back positioned where this stream stopped.
        if (track_offset_)
        {
            auto off = offset_.load(std::memory_order_acquire);
            if (off <= static_cast<std::uint64_t>(
                           (std::numeric_limits<LONGLONG>::max)()))
            {
                LARGE_INTEGER pos{};
                pos.QuadPart = static_cast<LONGLONG>(off);
                std::ignore  = ::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
            }
        }
        offset_.store(0, std::memory_order_release);
        return {std::error_code{}, reinterpret_cast<native_handle_type>(h)};
    }

    /// Close the handle; completions still queued no longer move the position.
    void close_handle() noexcept
    {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        win_handle_base::close_handle();
    }

protected:
    struct slot_op : handle_io_op
    {
        std::atomic<bool> in_flight{false};
        std::uint32_t generation = 0;

        slot_op() noexcept : handle_io_op(&do_complete) {}

        static void do_complete(
            void* owner,
            scheduler_op* base,
            std::uint32_t /*bytes*/,
            std::uint32_t /*error*/)
        {
            auto* op = static_cast<slot_op*>(base);
            if (!owner)
            {
                auto keep = std::move(op->object_ref_);
                op->stop_cb.reset();
                auto c = std::move(op->cont);
                op->in_flight.store(false, std::memory_order_release);
                c.reset();
                return;
            }

            auto keep = std::move(op->object_ref_);
            finish(op).resume();
        }

        /// Decode the result and return the coroutine to resume.
        static std::coroutine_handle<> finish(slot_op* op) noexcept
        {
            auto* self = static_cast<win_slot_handle*>(op->owner);
            // A completion from before assign()/release() belongs to the
            // old handle; its byte count must not move the new position.
            if (self->track_offset_ && op->dwError == 0 &&
                op->bytes_transferred > 0 &&
                self->generation_.load(std::memory_order_acquire) ==
                    op->generation)
                self->offset_.fetch_add(
                    op->bytes_transferred, std::memory_order_acq_rel);

            op->stop_cb.reset();
            DWORD const err = normalize_handle_error(op->dwError, op->is_read);
            decode_results(
                op->ec_out, op->bytes_out,
                op->cancelled.load(std::memory_order_acquire),
                err != 0 ? iocp_make_err(err, /*accept_path=*/false)
                         : std::error_code{},
                op->is_read, static_cast<std::size_t>(op->bytes_transferred),
                op->empty_buffer);

            auto c                = std::move(op->cont);
            capy::executor_ref ex = op->ex;
            op->in_flight.store(false, std::memory_order_release);
            return dispatch_coro(ex, std::move(c));
        }
    };

    std::coroutine_handle<> start(
        slot_op& op,
        bool is_read,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        op.object_ref_ = detail::object_ref(&io_);
        op.reset();
        op.owner     = this;
        op.is_read   = is_read;
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token);

        sched_.work_started();
        op.generation = generation_.load(std::memory_order_acquire);
        op.in_flight.store(true, std::memory_order_release);
        return start_io(
            op, track_offset_ ? offset_.load(std::memory_order_acquire) : 0,
            param);
    }

    slot_op rd_;
    slot_op wr_;
    std::atomic<std::uint64_t> offset_{0};
    // Bumped by assign(), release() and close; tags each op.
    std::atomic<std::uint32_t> generation_{0};
    bool track_offset_;
};

/** Any number of positional ops: random_access_file, win_random_access_handle. */
class win_concurrent_handle : public win_handle_base
{
public:
    using win_handle_base::win_handle_base;

    // The recycled ops belong to the implementation's storage, which
    // survives recycling; only its destruction frees them.
    ~win_concurrent_handle()
    {
        while (auto* op = free_ops_.pop_front())
            delete op;
    }

    std::coroutine_handle<> read_some_at(
        std::uint64_t offset,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return start(
            true, offset, std::move(cont), ex, param, std::move(token), ec,
            bytes_out);
    }

    std::coroutine_handle<> write_some_at(
        std::uint64_t offset,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return start(
            false, offset, std::move(cont), ex, param, std::move(token), ec,
            bytes_out);
    }

    void cancel() noexcept
    {
        cancel_op(nullptr);
        request_cancel_all();
    }

    std::error_code assign(native_handle_type nh, handle_kind kind) noexcept
    {
        HANDLE h = reinterpret_cast<HANDLE>(nh);
        if (auto ec = check_and_register(h, kind))
            return ec;
        handle_ = h;
        return {};
    }

    capy::results<native_handle_type> release() noexcept
    {
        request_cancel_all();
        ::CancelIoEx(handle_, nullptr);
        bool idle;
        {
            std::lock_guard<win_mutex> lock(ops_mutex_);
            idle = outstanding_ops_.empty();
        }
        auto [ec, h] = detach_or_error(idle);
        if (ec)
            return {ec, invalid_native_handle};
        return {std::error_code{}, reinterpret_cast<native_handle_type>(h)};
    }

protected:
    struct concurrent_op
        : handle_io_op
        , intrusive_list<concurrent_op>::node
    {
        concurrent_op() noexcept : handle_io_op(&do_complete) {}

        // The continuation lives in the awaitable, so the op can go first.
        static void do_complete(
            void* owner,
            scheduler_op* base,
            std::uint32_t /*bytes*/,
            std::uint32_t /*error*/)
        {
            auto* op   = static_cast<concurrent_op*>(base);
            auto* self = static_cast<win_concurrent_handle*>(op->owner);
            // Dropped after the op is back on the free list, so a final
            // release never runs under ops_mutex_.
            auto keep = std::move(op->object_ref_);
            op->stop_cb.reset();

            if (!owner)
            {
                auto c = std::move(op->cont);
                self->recycle_op(op);
                c.reset();
                return;
            }

            finish(op).resume();
        }

        /// Decode the result and return the coroutine to resume.
        static std::coroutine_handle<> finish(concurrent_op* op) noexcept
        {
            auto* self = static_cast<win_concurrent_handle*>(op->owner);
            op->stop_cb.reset();
            DWORD const err = normalize_handle_error(op->dwError, op->is_read);
            decode_results(
                op->ec_out, op->bytes_out,
                op->cancelled.load(std::memory_order_acquire),
                err != 0 ? iocp_make_err(err, /*accept_path=*/false)
                         : std::error_code{},
                op->is_read, static_cast<std::size_t>(op->bytes_transferred),
                op->empty_buffer);

            auto c                = std::move(op->cont);
            capy::executor_ref ex = op->ex;
            // Once recycled, a concurrent initiation may refill the op.
            self->recycle_op(op);
            return dispatch_coro(ex, std::move(c));
        }
    };

    /// Move a finished op from `outstanding_ops_` to `free_ops_`.
    void recycle_op(concurrent_op* op) noexcept
    {
        std::lock_guard<win_mutex> lock(ops_mutex_);
        outstanding_ops_.remove(op);
        free_ops_.push_front(op);
    }

    void request_cancel_all() noexcept
    {
        std::lock_guard<win_mutex> lock(ops_mutex_);
        outstanding_ops_.for_each(
            [](concurrent_op* op) { op->request_cancel(); });
    }

    std::coroutine_handle<> start(
        bool is_read,
        std::uint64_t offset,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        concurrent_op* op;
        {
            std::lock_guard<win_mutex> lock(ops_mutex_);
            op = free_ops_.pop_front();
        }
        if (!op)
            op = new concurrent_op();
        op->object_ref_ = detail::object_ref(&io_);
        op->reset();
        op->owner     = this;
        op->is_read   = is_read;
        op->cont      = std::move(cont);
        op->ex        = ex;
        op->ec_out    = ec;
        op->bytes_out = bytes_out;
        op->start(token);

        sched_.work_started();
        {
            std::lock_guard<win_mutex> lock(ops_mutex_);
            outstanding_ops_.push_back(op);
        }
        return start_io(*op, offset, param);
    }

    win_mutex ops_mutex_;
    intrusive_list<concurrent_op> outstanding_ops_;
    intrusive_list<concurrent_op> free_ops_;
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif
