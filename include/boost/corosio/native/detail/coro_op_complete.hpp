//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_CORO_OP_COMPLETE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_CORO_OP_COMPLETE_HPP

#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/native/detail/coro_op.hpp>
#include <boost/capy/error.hpp>

#include <cstddef>
#include <memory>
#include <system_error>

/*
    Shared completion-tail helpers for proactor ops. Every IOCP and io_uring
    I/O handler ends the same way once its backend-specific result has been
    decoded into ec_out/bytes_out:

      1. disarm the stop_callback,
      2. on the shutdown-drain path (owner == nullptr) just break the
         object_ref_ keepalive cycle and return without resuming,
      3. otherwise resume the coroutine on its executor, dropping the
         keepalive only after the continuation has been handed off.

    The *decode* step (raw DWORD/res -> {ec, bytes, eof, canceled}) stays
    backend-specific because the raw encodings differ; in Phase 3 it is
    formalized as `Traits::decode_result`. These two helpers capture the
    backend-agnostic prologue and resume tail so the per-op handlers shrink to
    "drain-or-decode, then resume".
*/

namespace boost::corosio::detail {

/** Translate a decoded I/O result into `*ec_out`/`*bytes_out` using the
    error / transfer / cancelled / EOF priority shared by every native
    backend.

    The raw error encodings differ per backend (reactor positive `errno`,
    io_uring negative `res`, IOCP `DWORD`), so the native-error -> error_code
    step stays backend-local: the caller passes @a err already converted
    (an empty error_code means "no error"). This helper owns only the
    priority logic, which is byte-for-byte identical everywhere:

        bytes > 0                          -> err if set, else success
        cancelled                          -> operation_canceled
        err set                            -> err
        is_read && !empty                  -> end_of_file
        otherwise                          -> success

    A transfer outranks the cancellation flag: the stream contracts
    require a completed transfer to be reported verbatim — a stop
    request that lost the race changes nothing, and the next operation
    on the still-stopped token reports `canceled`. With nothing
    transferred, the flag outranks the raw completion error: a
    cancellation request is what tears pending ops down locally (close,
    stop), and the flag normalizes whichever error that teardown
    surfaced (and it outranks the EOF mapping for the same reason: an
    aborted read is `canceled`, not `eof`).

    The byte count is always stored — never zeroed by cancellation.

    @param ec_out        Error destination (may be null).
    @param bytes_out     Byte-count destination (null for connect/wait/
                         accept, which report no count).
    @param cancelled     The op's cancellation flag.
    @param err           Backend error already converted to error_code, or a
                         default-constructed error_code on success.
    @param is_read       True only for reads that should map a 0-byte
                         completion to EOF — false for writes, connect, wait,
                         and datagrams (a 0-byte datagram is success, not EOF).
    @param bytes         Bytes transferred.
    @param empty_buffer  True when the submitted buffer was zero-length,
                         which suppresses the otherwise-spurious EOF.
*/
inline void
decode_results(
    std::error_code* ec_out,
    std::size_t* bytes_out,
    bool cancelled,
    std::error_code err,
    bool is_read,
    std::size_t bytes,
    bool empty_buffer) noexcept
{
    if (bytes_out)
        *bytes_out = bytes;
    if (!ec_out)
        return;
    if (bytes > 0)
        *ec_out = err;
    else if (cancelled)
        *ec_out = capy::error::canceled;
    else if (err)
        *ec_out = err;
    else if (is_read && !empty_buffer)
        *ec_out = capy::error::eof;
    else
        *ec_out = {};
}

/** Completion prologue shared by every proactor handler.

    Disarms the stop_callback, then detects the shutdown-drain path.

    @param owner The scheduler pointer (nullptr during shutdown drain).
    @param self  The completing op.
    @return True if this was a shutdown drain — the caller must `return`
            immediately without decoding or resuming. On that path the
            awaiting coroutine is abandoned (see `coro_op::destroy_awaiting`)
            and the object_ref_ keepalive dropped, which may destroy the impl
            and with it the op storage.
*/
inline bool
coro_drain_if_shutdown(void* owner, coro_op* self) noexcept
{
    if (owner == nullptr)
    {
        self->destroy_awaiting();
        return true;
    }
    self->stop_cb.reset();
    return false;
}

/** Resume tail shared by every proactor handler.

    Resumes the op's coroutine on its executor and then drops the object_ref_
    keepalive. The keepalive is moved into a local that is released *after*
    `resume()` returns, matching the existing io_uring ordering: the impl (and
    therefore this op's storage) may be destroyed as the local goes out of
    scope, so nothing may touch `*self` after the resume.

    @pre `self->ec_out`/`bytes_out` have already been written by the
         backend's decode step.
*/
inline void
coro_resume(coro_op* self) noexcept
{
    // Clear the keepalive before publishing the continuation: a strand
    // drained on another thread can reuse this op via reset() the instant
    // it runs, so this write must be ordered before the publish, not after.
    auto suicide = std::move(self->object_ref_);
    auto c       = std::move(self->cont);
    auto ex      = self->ex;
    auto next    = dispatch_coro(ex, std::move(c));
    next.resume();
    // suicide drops here; may destroy impl + self.
}

/** Resume tail for an op whose record returns to a cache.

    As `coro_resume(self)`, but calls @p release once nothing more is
    read from `*self` and before the coroutine is resumed, so the
    resumed caller can start another operation on the same record.
    The keepalive is held across the call, so @p release may use the
    object that owns the cache.

    @param self The completed operation.
    @param release Returns `*self` to its cache.
*/
template<class Release>
void
coro_resume(coro_op* self, Release release) noexcept
{
    auto suicide = std::move(self->object_ref_);
    auto c       = std::move(self->cont);
    auto ex      = self->ex;
    release();
    auto next = dispatch_coro(ex, std::move(c));
    next.resume();
}

} // namespace boost::corosio::detail

#endif
