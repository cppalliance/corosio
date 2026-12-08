//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_TYPES_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_TYPES_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/native/detail/uring/uring_acceptor_ops.hpp>
#include <boost/corosio/native/detail/uring/uring_buffer.hpp>
#include <boost/corosio/native/detail/uring/uring_dgram_ops.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>
#include <boost/corosio/native/detail/uring/uring_multishot_acceptor.hpp>
#include <boost/corosio/native/detail/uring/uring_socket_ops.hpp>
#include <boost/corosio/native/detail/uring/uring_socket_service_base.hpp>
#include <boost/corosio/native/detail/native_socket_base.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/msg_flags.hpp>
#include <boost/corosio/native/detail/validate_fd.hpp>
#include <boost/corosio/detail/local_datagram_service.hpp>
#include <boost/corosio/detail/local_stream_acceptor_service.hpp>
#include <boost/corosio/detail/local_stream_service.hpp>
#include <boost/corosio/detail/tcp_acceptor_service.hpp>
#include <boost/corosio/detail/tcp_service.hpp>
#include <boost/corosio/detail/udp_service.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_datagram_socket.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>

#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace boost::corosio::detail {

class uring_tcp_service;
class uring_tcp_acceptor_service; // Task 18
class uring_local_stream_service;
class uring_local_stream_acceptor_service;
class uring_udp_service;
class uring_local_datagram_service;

/** TCP socket implementation for io_uring.

    Implements `tcp_socket::implementation` using a proactor model:
    read, write, and connect operations are submitted to the kernel
    via `uring_submit_op` and complete through the ring's CQE path.

    The service holds one intrusive reference for as long as the impl
    is live; in-flight ops hold an additional `object_ref_` keepalive so
    the kernel's user-data pointer remains valid until the CQE arrives.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe. A socket must not have two operations of
    the same type in flight simultaneously.
*/
class BOOST_COROSIO_DECL uring_tcp_socket final
    : public native_socket_base<
          uring_tcp_socket,
          tcp_socket::implementation,
          endpoint>
    , public intrusive_list<uring_tcp_socket>::node
{
    friend uring_tcp_service;

    uring_scheduler* sched_ = nullptr;
    uring_tcp_service* svc_ = nullptr;

    // fd_, family_, and local_endpoint_ are provided by native_socket_base
    // (shared with the reactor sockets), along with native_handle(),
    // is_open(), set_option(), get_option(), and lazy local_endpoint().
    using endpoint_state = socket_endpoint_state;
    mutable std::atomic<endpoint_state> remote_endpoint_state_{
        endpoint_state::unresolved};
    mutable endpoint remote_endpoint_;

    // Per-fd op slots — embedded to eliminate per-call heap allocation.
    // Single-pending invariant per slot: at most one read, write, or
    // connect in flight on this socket at any time (the awaitable
    // contract).
    uring_read_op rd_;
    uring_write_op wr_;
    uring_connect_op conn_;
    uring_wait_op wait_op_;

    mutable detail::speculative_state spec_;

public:
    /** Construct with service and scheduler references.

        Both refs must outlive this socket.  `sched_` and `svc_` are
        intentionally separate so service subclasses can pass a
        different scheduler if needed.

        @param svc   The owning service (Task 13).
        @param sched The io_uring scheduler owned by the context.
    */
    explicit uring_tcp_socket(
        uring_tcp_service& svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , svc_(&svc)
    {
    }

    ~uring_tcp_socket() override
    {
        if (fd_ >= 0)
            ::close(
                fd_); // LCOV_EXCL_LINE backstop: close_socket() clears fd_ before destroy
    }

    // ----------------------------------------------------------------
    // io_stream::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override
    {
        bool const stop_now = token.stop_possible() && token.stop_requested();

        capy::mutable_buffer single;
        if (buffers.try_single(single))
        {
            bool const empty_buf = (single.size() == 0);
            ssize_t n            = 0;
            int err              = 0;
            bool have_sync_res   = false;

            if (fd_ < 0)
            {
                have_sync_res = true;
                n             = -1;
                err           = EBADF;
            }
            else if (stop_now || empty_buf)
            {
                have_sync_res = true;
            }
            else if (spec_.may_speculate_read())
            {
                n = uring_direct_read_one(fd_, single.data(), single.size());
                if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                {
                    have_sync_res = true;
                    if (n < 0)
                        err = errno;
                    else
                        spec_.on_read_success();
                }
                else
                {
                    spec_.on_read_exhausted();
                }
            }

            if (have_sync_res)
            {
                if (sched_->try_consume_inline_budget())
                {
                    decode_results(
                        ec, bytes, stop_now,
                        err ? make_err(err) : std::error_code{},
                        /*is_read=*/true,
                        n < 0 ? 0u : static_cast<std::size_t>(n), empty_buf);
                    return dispatch_coro(ex, std::move(cont));
                }
                rd_.prepare_single(
                    std::move(cont), ex, ec, bytes, fd_, sched_,
                    detail::object_ref(this), &spec_, single, token);
                if (stop_now)
                {
                    rd_.cancelled.store(true, std::memory_order_release);
                }
                else
                {
                    if (err)
                        rd_.empty_buffer = false;
                    rd_.res = (n < 0) ? -err : static_cast<int>(n);
                }
                sched_->work_started_for_io();
                sched_->post_deferred(&rd_);
                return std::noop_coroutine();
            }

            rd_.prepare_single(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, single, token);
            sched_->work_started_for_io();
            if (rd_.cancelled.load(std::memory_order_acquire))
            {
                sched_->post_deferred(&rd_);
                return std::noop_coroutine();
            }
            uring_submit_op(*sched_, &rd_);
            return std::noop_coroutine();
        }

        iovec iovecs[uring_max_iov];
        int const iovec_count = copy_to_iovec(buffers, iovecs);
        bool const empty_buf  = (iovec_count == 0);

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = false;
        if (fd_ < 0)
        {
            have_sync_res = true;
            n             = -1;
            err           = EBADF;
        }
        else if (stop_now || empty_buf)
        {
            have_sync_res = true;
        }
        if (!have_sync_res && spec_.may_speculate_read())
        {
            n = uring_direct_read(fd_, iovecs, iovec_count);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
                if (n >= 0)
                    spec_.on_read_success();
            }
            else
            {
                spec_.on_read_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/true, n < 0 ? 0u : static_cast<std::size_t>(n),
                    empty_buf);
                return dispatch_coro(ex, std::move(cont));
            }
            rd_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, token);
            if (stop_now)
            {
                rd_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                if (err)
                    rd_.empty_buffer = false;
                rd_.res = (n < 0) ? -err : static_cast<int>(n);
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&rd_);
            return std::noop_coroutine();
        }

        rd_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, token);
        sched_->work_started_for_io();
        if (rd_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&rd_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &rd_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> write_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override
    {
        bool const stop_now = token.stop_possible() && token.stop_requested();

        capy::mutable_buffer single;
        if (buffers.try_single(single))
        {
            bool const empty_buf = (single.size() == 0);
            ssize_t n            = 0;
            int err              = 0;
            bool have_sync_res   = false;

            if (fd_ < 0)
            {
                have_sync_res = true;
                n             = -1;
                err           = EBADF;
            }
            else if (stop_now || empty_buf)
            {
                have_sync_res = true;
            }
            else if (
                spec_.may_speculate_write() && !sched_->write_may_join_batch())
            {
                n = uring_direct_write_one(fd_, single.data(), single.size());
                if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                {
                    have_sync_res = true;
                    if (n < 0)
                        err = errno;
                }
                else
                {
                    spec_.on_write_exhausted();
                }
            }

            if (have_sync_res)
            {
                if (sched_->try_consume_inline_budget())
                {
                    decode_results(
                        ec, bytes, stop_now,
                        err ? make_err(err) : std::error_code{},
                        /*is_read=*/false,
                        n < 0 ? 0u : static_cast<std::size_t>(n),
                        /*empty_buffer=*/false);
                    return dispatch_coro(ex, std::move(cont));
                }
                wr_.prepare_single(
                    std::move(cont), ex, ec, bytes, fd_, sched_,
                    detail::object_ref(this), &spec_, single, token);
                if (stop_now)
                {
                    wr_.cancelled.store(true, std::memory_order_release);
                }
                else
                {
                    if (err)
                        wr_.empty_buffer = false;
                    wr_.res = (n < 0) ? -err : static_cast<int>(n);
                }
                sched_->work_started_for_io();
                sched_->post_deferred(&wr_);
                return std::noop_coroutine();
            }

            wr_.prepare_single(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, single, token);
            sched_->work_started_for_io();
            if (wr_.cancelled.load(std::memory_order_acquire))
            {
                sched_->post_deferred(&wr_);
                return std::noop_coroutine();
            }
            uring_submit_op(*sched_, &wr_);
            return std::noop_coroutine();
        }

        iovec iovecs[uring_max_iov];
        int const iovec_count = copy_to_iovec(buffers, iovecs);
        bool const empty_buf  = (iovec_count == 0);

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = false;
        if (fd_ < 0)
        {
            have_sync_res = true;
            n             = -1;
            err           = EBADF;
        }
        else if (stop_now || empty_buf)
        {
            have_sync_res = true;
        }
        // A queued batch enters the kernel anyway; joining it spares
        // this write a syscall of its own.
        if (!have_sync_res && spec_.may_speculate_write() &&
            !sched_->write_may_join_batch())
        {
            n = uring_direct_write(fd_, iovecs, iovec_count);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
            }
            else
            {
                spec_.on_write_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                return dispatch_coro(ex, std::move(cont));
            }
            wr_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, token);
            if (stop_now)
            {
                wr_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                if (err)
                    wr_.empty_buffer = false;
                wr_.res = (n < 0) ? -err : static_cast<int>(n);
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&wr_);
            return std::noop_coroutine();
        }

        wr_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, token);
        sched_->work_started_for_io();
        if (wr_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wr_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wr_);
        return std::noop_coroutine();
    }

    // ----------------------------------------------------------------
    // tcp_socket::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        bool stop_now = token.stop_possible() && token.stop_requested();
        if (stop_now)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (ec)
                    *ec = capy::error::canceled;
                return dispatch_coro(ex, std::move(cont));
            }
            conn_.addrlen = to_sockaddr(ep, this->native_family(), conn_.addr);
            conn_.prepare(
                std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), ep,
                &remote_endpoint_, nullptr, token);
            conn_.cancelled.store(true, std::memory_order_release);
            sched_->work_started_for_io();
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }

        // A speculative ::connect would leave the fd in EINPROGRESS and
        // a subsequent IORING_OP_CONNECT would see EALREADY — avoid.
        conn_.addrlen = to_sockaddr(ep, this->native_family(), conn_.addr);
        conn_.local_state_out = &local_endpoint_state_;
        conn_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), ep,
            &remote_endpoint_, nullptr, token);
        sched_->work_started_for_io();
        if (conn_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &conn_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        int poll_flags = 0;
        switch (w)
        {
        case wait_type::read:
            poll_flags = POLLIN;
            break;
        case wait_type::write:
            poll_flags = POLLOUT;
            break;
        case wait_type::error:
            poll_flags = POLLPRI | POLLERR | POLLHUP;
            break;
        }
        wait_op_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), poll_flags,
            token);
        sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wait_op_);
        return std::noop_coroutine();
    }

    std::error_code shutdown(tcp_socket::shutdown_type what) noexcept override
    {
        if (::shutdown(fd_, static_cast<int>(what)) != 0)
            return make_err(errno);
        return {};
    }

    // native_handle() / set_option() / get_option() are inherited from
    // native_socket_base.

    native_handle_type release_socket() noexcept override
    {
        // Flush while the fd is still open so the kernel resolves
        // pending SQEs before the caller can close and recycle the
        // number (same reasoning as close_socket).
        // A connect completing after this belongs to the descriptor
        // the caller takes; see close_socket().
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
            sched_->flush_after_cancel(fd_, {&rd_, &wr_, &conn_, &wait_op_});
        int fd           = fd_;
        fd_              = -1;
        family_          = AF_UNSPEC;
        local_endpoint_  = endpoint{};
        remote_endpoint_ = endpoint{};
        local_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
        return fd;
    }

    void cancel() noexcept override
    {
        if (fd_ >= 0)
            sched_->cancel_ops({&rd_, &wr_, &conn_, &wait_op_});
    }

    /// Cancel in-flight ops, close the fd, and reset cached endpoints.
    /// Called by the service on close()/teardown. The flush runs while
    /// the fd is still open, so no queued SQE can name a recycled number.
    void close_socket() noexcept
    {
        // A connect completing after this must not write endpoints into
        // a closed impl that may be recycled.
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
        {
            sched_->flush_after_cancel(fd_, {&rd_, &wr_, &conn_, &wait_op_});
            ::close(fd_);
            fd_ = -1;
        }
        family_          = AF_UNSPEC;
        local_endpoint_  = endpoint{};
        remote_endpoint_ = endpoint{};
        local_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
    }

    /** Recycle into the owning service's pool at zero references.

        Defined out-of-line after `uring_tcp_service` — its body needs
        the service's complete type to reach the private `pool_`
        member (reachable because this impl is a friend), and this
        non-template member would otherwise require it right here,
        before the service class exists in the file.
    */
    void retire() noexcept override;

    /** Reset op slots, cached endpoints, and the speculation hint for
        recycling.

        `close_socket()` already closed fd_ before the refcount reached
        zero; each op's own `prepare()` overwrites its iovec/addr scratch
        before the next use. What is left: the endpoints and their
        resolution state (a connect completing on another thread can
        write them after close), `family_` (a recycled socket must not
        report the prior session's family before it is set again), the
        speculation hint (a per-connection performance heuristic
        that must not leak into the next logical connection), and the
        `stop_cb` invariant on every op slot.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        // A connect completing on another thread while the socket closed
        // can still have written these.
        local_endpoint_  = endpoint{};
        remote_endpoint_ = endpoint{};
        local_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_relaxed);
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_relaxed);
        BOOST_COROSIO_ASSERT(!rd_.stop_cb);
        BOOST_COROSIO_ASSERT(!wr_.stop_cb);
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
        family_ = AF_UNSPEC;
        spec_.reset();
    }

    endpoint remote_endpoint() const noexcept override
    {
        auto const st = remote_endpoint_state_.load(std::memory_order_acquire);
        if (st == endpoint_state::resolved || st == endpoint_state::unresolved)
            return remote_endpoint_;
        return resolve_lazy_endpoint(
            remote_endpoint_state_, remote_endpoint_, fd_, &::getpeername);
    }
};

/** TCP socket service for io_uring.

    Owns all `uring_tcp_socket` implementations for an `io_context`.
    Satisfies the `tcp_service` interface so the generic `tcp_socket`
    front-end can call `open_socket` and `bind_socket` transparently.

    Socket impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_tcp_service final
    : public uring_socket_service_base<
          uring_tcp_service,
          tcp_service,
          uring_tcp_socket>
{
    using base_service = uring_socket_service_base<
        uring_tcp_service,
        tcp_service,
        uring_tcp_socket>;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = tcp_service;

    /** Construct the TCP service.

        @param ctx The owning execution context. The io_uring scheduler
            must already be registered.
    */
    explicit uring_tcp_service(capy::execution_context& ctx) : base_service(ctx)
    {
    }

    // construct / destroy / shutdown / close / scheduler() are inherited
    // from uring_socket_service_base. The methods below are TCP-specific.

    /** Open a socket fd and associate it with an impl.

        Creates a non-blocking, close-on-exec socket via `socket(2)`.

        @param impl   The socket implementation to initialise.
        @param family Address family (e.g. `AF_INET`, `AF_INET6`).
        @param type   Socket type (e.g. `SOCK_STREAM`).
        @param protocol Protocol number (e.g. `IPPROTO_TCP`).
        @return Error code on failure, empty on success.
    */
    std::error_code open_socket(
        tcp_socket::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& sock = static_cast<uring_tcp_socket&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (sock.fd_ >= 0)
            sock.close_socket();
        // LCOV_EXCL_STOP
        sock.fd_     = fd;
        sock.family_ = family;
        // Mirror epoll/select: IPv6 sockets default to v6-only so they
        // behave consistently across platforms regardless of the kernel
        // default for /proc/sys/net/ipv6/bindv6only.
        if (family == AF_INET6)
        {
            int one = 1;
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        }
        return {};
    }

    /** Adopt a pre-created fd into an impl.

        Takes ownership of `fd` on success; the caller retains
        ownership on failure.

        @param impl The socket implementation to assign to.
        @param fd   A valid, open, non-blocking IP stream fd.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        tcp_socket::implementation& impl, native_handle_type fd) override
    {
        auto& sock = static_cast<uring_tcp_socket&>(impl);
        int nfd    = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_STREAM, true))
            return ec;

        sock.fd_ = nfd;

        sock.local_endpoint_  = endpoint{};
        sock.remote_endpoint_ = endpoint{};

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
        {
            sock.set_local_endpoint(sockaddr_to_endpoint(local));
            sock.family_ = local.ss_family;
        }
        else
        {
            sock.set_local_endpoint(endpoint{});
        }

        sockaddr_storage remote{};
        socklen_t remote_len = sizeof(remote);
        if (::getpeername(
                sock.fd_, reinterpret_cast<sockaddr*>(&remote), &remote_len) ==
            0)
            sock.remote_endpoint_ = sockaddr_to_endpoint(remote);
        sock.remote_endpoint_state_.store(
            uring_tcp_socket::endpoint_state::resolved,
            std::memory_order_release);

        return {};
    }

    /** Bind the socket and capture the local endpoint via `getsockname`.

        @param impl The socket implementation to bind.
        @param ep   The local endpoint to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code
    bind_socket(tcp_socket::implementation& impl, endpoint ep) override
    {
        auto& sock = static_cast<uring_tcp_socket&>(impl);
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(sock.fd_, reinterpret_cast<sockaddr*>(&addr), len) < 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            sock.set_local_endpoint(sockaddr_to_endpoint(local));
        else
            sock.set_local_endpoint(endpoint{});
        return {};
    }

    /** Wrap an already-accepted fd as a new socket impl.

        Called by the acceptor service after `accept(2)` returns a
        connected fd. Both local and remote endpoints are marked
        `lazy_pending` and resolved via `getsockname`/`getpeername` on
        first access.

        @param fd Accepted file descriptor (must be non-blocking).
        @return Raw pointer to the registered impl.
    */
    uring_tcp_socket* adopt_fd(int fd)
    {
        auto* p = this->acquire_impl();
        p->fd_     = fd;
        p->family_ = AF_UNSPEC;
        // Mark both endpoints as authoritative-but-unresolved. The
        // accessors fetch them via getsockname/getpeername on first
        // call, avoiding syscalls on accept-heavy paths that never
        // query them and avoiding shared-buffer races in multishot
        // accept.
        p->mark_local_endpoint_lazy();
        p->remote_endpoint_state_.store(
            uring_tcp_socket::endpoint_state::lazy_pending,
            std::memory_order_release);

        return p;
    }
};

inline void
uring_tcp_socket::retire() noexcept
{
    svc_->pool_.recycle(this);
}

/** TCP acceptor implementation for io_uring.

    Inherits the multishot machinery (parked-fd queue, waiter queue,
    CQE drain on destruction) from `uring_multishot_acceptor_base`.
    This class adds only the `accept()` override (matching
    `tcp_acceptor::implementation`'s exact signature) and the
    `adopt_thunk` static that wraps an accepted fd via
    `uring_tcp_service::adopt_fd`.
*/
class BOOST_COROSIO_DECL uring_tcp_acceptor final
    : public uring_multishot_acceptor_base<
          uring_tcp_acceptor,
          tcp_acceptor::implementation,
          endpoint,
          uring_tcp_service,
          uring_tcp_acceptor_service>
{
    friend uring_tcp_acceptor_service;

    using base_type = uring_multishot_acceptor_base<
        uring_tcp_acceptor,
        tcp_acceptor::implementation,
        endpoint,
        uring_tcp_service,
        uring_tcp_acceptor_service>;

    // Error-wait slot; read waits complete from the delivery queue.
    // See the wait() override.
    uring_wait_op wait_op_;

public:
    explicit uring_tcp_acceptor(
        uring_tcp_acceptor_service& svc,
        uring_scheduler& sched,
        uring_tcp_service& peer_svc) noexcept
        : base_type(svc, sched, peer_svc)
    {
    }

    /** Extend the base reset with this acceptor's own `wait_op_` slot.

        @pre refs_ == 0, no wait in flight (see base_type::reuse()).
    */
    void reuse() noexcept
    {
        base_type::reuse();
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
    }

    /// Cancel this acceptor's readiness wait, if one is in flight.
    void cancel_wait_op() noexcept
    {
        wait_op_.request_cancel();
        if (this->fd_ >= 0)
            this->sched_->cancel_ops({&wait_op_});
    }

    std::coroutine_handle<> accept(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token token,
        std::error_code* ec,
        io_object::implementation** impl_out) override
    {
        return base_type::dispatch_or_queue(
            std::move(cont), ex, token, ec, impl_out);
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        // Closed-object contract: complete with bad_file_descriptor
        // instead of parking a waiter no accept machinery will signal.
        if (this->fd_ < 0)
        {
            auto* op   = this->acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = EBADF;
            this->sched_->post(op);
            return std::noop_coroutine();
        }
        // A live arming drains the kernel queue as connections
        // arrive, so a poll on the listener would miss them; read
        // waits complete from the delivery queue.
        if (w == wait_type::read)
        {
            this->park_read_wait(std::move(cont), ex, token, ec);
            return std::noop_coroutine();
        }
        // Writability carries no meaning for a listening socket;
        // fail uniformly instead of never completing.
        if (w == wait_type::write)
        {
            auto* op   = this->acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = ENOTSUP;
            this->sched_->post(op);
            return std::noop_coroutine();
        }
        // Errors are not consumed by the accept machinery, so the
        // error wait still polls the descriptor.
        wait_op_.prepare(
            std::move(cont), ex, ec, this->fd_, this->sched_, detail::object_ref(this),
            POLLPRI | POLLERR | POLLHUP, token);
        this->sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            this->sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*this->sched_, &wait_op_);
        return std::noop_coroutine();
    }

    static io_object::implementation* adopt_thunk(
        void* peer_service,
        int fd) noexcept
    {
        auto* svc = static_cast<uring_tcp_service*>(peer_service);
        return svc->adopt_fd(fd);
    }
};

/** TCP acceptor service for io_uring.

    Owns all `uring_tcp_acceptor` implementations for an `io_context`.
    Satisfies the `tcp_acceptor_service` interface so the generic
    `tcp_acceptor` front-end can call `open_acceptor_socket`,
    `bind_acceptor`, and `listen_acceptor` transparently.

    Acceptor impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_tcp_acceptor_service final
    : public tcp_acceptor_service
{
    template<class, class, class, class, class>
    friend class uring_multishot_acceptor_base;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = tcp_acceptor_service;

    /** Construct the TCP acceptor service.

        @param ctx The owning execution context. Both the io_uring scheduler
            and the TCP socket service must already be registered.
    */
    explicit uring_tcp_acceptor_service(capy::execution_context& ctx)
        : sched_(&ctx.use_service<uring_scheduler>())
        , peer_svc_(&ctx.use_service<uring_tcp_service>())
    {
    }

    void shutdown() override
    {
        // See uring_socket_service_base::shutdown(): snapshot under an
        // acquired reference, cancel without the pool lock held;
        // shutdown() sets shutting-down and takes the snapshot in one
        // critical section, so a cancel that drops the last ref deletes
        // rather than recycles.
        std::vector<uring_tcp_acceptor*> live;
        pool_.shutdown(
            [&](uring_tcp_acceptor* a)
            {
                acquire(a);
                live.push_back(a);
            });
        for (auto* a : live)
        {
            a->abort_all();
            release(a);
        }
    }

    io_object::implementation* construct() override
    {
        return acquire_impl();
    }

    void destroy(io_object::implementation* p) override
    {
        if (!p)
            return;
        release(static_cast<uring_tcp_acceptor*>(p));
    }

    // Close the fd eagerly when tcp_acceptor::close() is called, before
    // destroy() releases the service's reference and retire() may
    // recycle this impl.
    void close(io_object::handle& h) override
    {
        auto* acc = static_cast<uring_tcp_acceptor*>(h.get());
        if (acc && acc->fd_ >= 0)
        {
            // Close only once no queued SQE can name the listener.
            acc->flush_listener();
            ::close(acc->fd_);
            acc->fd_             = -1;
            acc->set_family(AF_UNSPEC);
            acc->local_endpoint_ = endpoint{};
        }
    }

    /** Create a non-blocking, close-on-exec socket for accepting.

        @param impl   The acceptor implementation to initialise.
        @param family Address family (e.g. `AF_INET`, `AF_INET6`).
        @param type   Socket type (e.g. `SOCK_STREAM`).
        @param protocol Protocol number (e.g. `IPPROTO_TCP`).
        @return Error code on failure, empty on success.
    */
    std::error_code open_acceptor_socket(
        tcp_acceptor::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& acc = static_cast<uring_tcp_acceptor&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (acc.fd_ >= 0)
        {
            acc.flush_listener();
            ::close(acc.fd_);
        }
        // LCOV_EXCL_STOP
        acc.fd_ = fd;
        acc.set_family(family);
        // Match epoll/select: IPv6 acceptors default to dual-stack
        // (v6-only=false) so they accept both IPv4 and IPv6 connections.
        if (family == AF_INET6)
        {
            int zero = 0;
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
        }
        return {};
    }

    /** Adopt an already-listening descriptor.

        @param impl The acceptor implementation to assign to.
        @param fd   The native socket to adopt.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        tcp_acceptor::implementation& impl, native_handle_type fd) override
    {
        auto& acc = static_cast<uring_tcp_acceptor&>(impl);
        int nfd   = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_STREAM, true))
            return ec;

        acc.adopt_listening_fd(nfd);

        acc.local_endpoint_ = endpoint{};
        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                nfd, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
        {
            acc.local_endpoint_ = sockaddr_to_endpoint(local);
            acc.set_family(local.ss_family);
        }

        return {};
    }

    /** Bind an open acceptor and capture the local endpoint.

        @param impl The acceptor implementation to bind.
        @param ep   The local endpoint to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code
    bind_acceptor(tcp_acceptor::implementation& impl, endpoint ep) override
    {
        auto& acc = static_cast<uring_tcp_acceptor&>(impl);
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(acc.fd_, reinterpret_cast<sockaddr*>(&addr), len) < 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                acc.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            acc.local_endpoint_ = sockaddr_to_endpoint(local);
        return {};
    }

    /** Start listening.

        Connections wait in the kernel backlog until an accept asks
        for one.

        @param impl    The acceptor implementation to listen on.
        @param backlog Maximum pending-connection queue length.
        @return Error code on failure, empty on success.
    */
    std::error_code
    listen_acceptor(tcp_acceptor::implementation& impl, int backlog) override
    {
        auto& acc = static_cast<uring_tcp_acceptor&>(impl);
        if (::listen(acc.fd_, backlog) < 0)
            return make_err(errno);
        acc.prepare_listen();
        return {};
    }

    /// Return the scheduler used by acceptors created by this service.
    uring_scheduler& scheduler() noexcept
    {
        return *sched_;
    }

private:
    /// Pop a recycled impl or news one, with the service reference held.
    uring_tcp_acceptor* acquire_impl()
    {
        return pool_.acquire(*this, *sched_, *peer_svc_);
    }

    uring_scheduler* sched_;
    uring_tcp_service* peer_svc_;
    object_pool<uring_tcp_acceptor> pool_;
};

/** Unix domain stream socket implementation for io_uring.

    Implements `local_stream_socket::implementation` using a proactor
    model: read, write, and connect operations are submitted to the
    kernel via `uring_submit_op` and complete through the ring's
    CQE path.

    The service holds one intrusive reference for as long as the impl
    is live; in-flight ops hold an additional `object_ref_` keepalive so
    the kernel's user-data pointer remains valid until the CQE arrives.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe. A socket must not have two operations of
    the same type in flight simultaneously.
*/
class BOOST_COROSIO_DECL uring_local_stream_socket final
    : public native_socket_base<
          uring_local_stream_socket,
          local_stream_socket::implementation,
          corosio::local_endpoint>
    , public intrusive_list<uring_local_stream_socket>::node
{
    friend uring_local_stream_service;

    uring_scheduler* sched_          = nullptr;
    uring_local_stream_service* svc_ = nullptr;

    // fd_ and local_endpoint_ live in native_socket_base, which also
    // provides native_handle/is_open/set_option/get_option/local_endpoint.
    using endpoint_state = uring_endpoint_state;
    mutable std::atomic<endpoint_state> remote_endpoint_state_{
        endpoint_state::unresolved};
    mutable corosio::local_endpoint remote_endpoint_;

    // Per-fd op slots — embedded to eliminate per-call heap allocation.
    // Single-pending invariant per slot.
    uring_read_op rd_;
    uring_write_op wr_;
    uring_local_connect_op conn_;
    uring_wait_op wait_op_;

    mutable detail::speculative_state spec_;

public:
    /** Construct with service and scheduler references.

        Both refs must outlive this socket.

        @param svc   The owning service.
        @param sched The io_uring scheduler owned by the context.
    */
    explicit uring_local_stream_socket(
        uring_local_stream_service& svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , svc_(&svc)
    {
    }

    ~uring_local_stream_socket() override
    {
        if (fd_ >= 0)
            ::close(
                fd_); // LCOV_EXCL_LINE backstop: close_socket() clears fd_ before destroy
    }

    // ----------------------------------------------------------------
    // io_stream::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override
    {
        bool const stop_now = token.stop_possible() && token.stop_requested();

        capy::mutable_buffer single;
        if (buffers.try_single(single))
        {
            bool const empty_buf = (single.size() == 0);
            ssize_t n            = 0;
            int err              = 0;
            bool have_sync_res   = false;

            if (fd_ < 0)
            {
                have_sync_res = true;
                n             = -1;
                err           = EBADF;
            }
            else if (stop_now || empty_buf)
            {
                have_sync_res = true;
            }
            else if (spec_.may_speculate_read())
            {
                n = uring_direct_read_one(fd_, single.data(), single.size());
                if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                {
                    have_sync_res = true;
                    if (n < 0)
                        err = errno;
                    else
                        spec_.on_read_success();
                }
                else
                {
                    spec_.on_read_exhausted();
                }
            }

            if (have_sync_res)
            {
                if (sched_->try_consume_inline_budget())
                {
                    decode_results(
                        ec, bytes, stop_now,
                        err ? make_err(err) : std::error_code{},
                        /*is_read=*/true,
                        n < 0 ? 0u : static_cast<std::size_t>(n), empty_buf);
                    return dispatch_coro(ex, std::move(cont));
                }
                rd_.prepare_single(
                    std::move(cont), ex, ec, bytes, fd_, sched_,
                    detail::object_ref(this), &spec_, single, token);
                if (stop_now)
                {
                    rd_.cancelled.store(true, std::memory_order_release);
                }
                else
                {
                    if (err)
                        rd_.empty_buffer = false;
                    rd_.res = (n < 0) ? -err : static_cast<int>(n);
                }
                sched_->work_started_for_io();
                sched_->post_deferred(&rd_);
                return std::noop_coroutine();
            }

            rd_.prepare_single(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, single, token);
            sched_->work_started_for_io();
            if (rd_.cancelled.load(std::memory_order_acquire))
            {
                sched_->post_deferred(&rd_);
                return std::noop_coroutine();
            }
            uring_submit_op(*sched_, &rd_);
            return std::noop_coroutine();
        }

        iovec iovecs[uring_max_iov];
        int const iovec_count = copy_to_iovec(buffers, iovecs);
        bool const empty_buf  = (iovec_count == 0);

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = false;
        if (fd_ < 0)
        {
            have_sync_res = true;
            n             = -1;
            err           = EBADF;
        }
        else if (stop_now || empty_buf)
        {
            have_sync_res = true;
        }
        if (!have_sync_res && spec_.may_speculate_read())
        {
            n = uring_direct_read(fd_, iovecs, iovec_count);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
                if (n >= 0)
                    spec_.on_read_success();
            }
            else
            {
                spec_.on_read_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/true, n < 0 ? 0u : static_cast<std::size_t>(n),
                    empty_buf);
                return dispatch_coro(ex, std::move(cont));
            }
            rd_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, token);
            if (stop_now)
            {
                rd_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                if (err)
                    rd_.empty_buffer = false;
                rd_.res = (n < 0) ? -err : static_cast<int>(n);
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&rd_);
            return std::noop_coroutine();
        }

        rd_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, token);
        sched_->work_started_for_io();
        if (rd_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&rd_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &rd_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> write_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override
    {
        bool const stop_now = token.stop_possible() && token.stop_requested();

        capy::mutable_buffer single;
        if (buffers.try_single(single))
        {
            bool const empty_buf = (single.size() == 0);
            ssize_t n            = 0;
            int err              = 0;
            bool have_sync_res   = false;

            if (fd_ < 0)
            {
                have_sync_res = true;
                n             = -1;
                err           = EBADF;
            }
            else if (stop_now || empty_buf)
            {
                have_sync_res = true;
            }
            else if (
                spec_.may_speculate_write() && !sched_->write_may_join_batch())
            {
                n = uring_direct_write_one(fd_, single.data(), single.size());
                if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                {
                    have_sync_res = true;
                    if (n < 0)
                        err = errno;
                }
                else
                {
                    spec_.on_write_exhausted();
                }
            }

            if (have_sync_res)
            {
                if (sched_->try_consume_inline_budget())
                {
                    decode_results(
                        ec, bytes, stop_now,
                        err ? make_err(err) : std::error_code{},
                        /*is_read=*/false,
                        n < 0 ? 0u : static_cast<std::size_t>(n),
                        /*empty_buffer=*/false);
                    return dispatch_coro(ex, std::move(cont));
                }
                wr_.prepare_single(
                    std::move(cont), ex, ec, bytes, fd_, sched_,
                    detail::object_ref(this), &spec_, single, token);
                if (stop_now)
                {
                    wr_.cancelled.store(true, std::memory_order_release);
                }
                else
                {
                    if (err)
                        wr_.empty_buffer = false;
                    wr_.res = (n < 0) ? -err : static_cast<int>(n);
                }
                sched_->work_started_for_io();
                sched_->post_deferred(&wr_);
                return std::noop_coroutine();
            }

            wr_.prepare_single(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, single, token);
            sched_->work_started_for_io();
            if (wr_.cancelled.load(std::memory_order_acquire))
            {
                sched_->post_deferred(&wr_);
                return std::noop_coroutine();
            }
            uring_submit_op(*sched_, &wr_);
            return std::noop_coroutine();
        }

        iovec iovecs[uring_max_iov];
        int const iovec_count = copy_to_iovec(buffers, iovecs);
        bool const empty_buf  = (iovec_count == 0);

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = false;
        if (fd_ < 0)
        {
            have_sync_res = true;
            n             = -1;
            err           = EBADF;
        }
        else if (stop_now || empty_buf)
        {
            have_sync_res = true;
        }
        // A queued batch enters the kernel anyway; joining it spares
        // this write a syscall of its own.
        if (!have_sync_res && spec_.may_speculate_write() &&
            !sched_->write_may_join_batch())
        {
            n = uring_direct_write(fd_, iovecs, iovec_count);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
            }
            else
            {
                spec_.on_write_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                return dispatch_coro(ex, std::move(cont));
            }
            wr_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, token);
            if (stop_now)
            {
                wr_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                if (err)
                    wr_.empty_buffer = false;
                wr_.res = (n < 0) ? -err : static_cast<int>(n);
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&wr_);
            return std::noop_coroutine();
        }

        wr_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, token);
        sched_->work_started_for_io();
        if (wr_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wr_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wr_);
        return std::noop_coroutine();
    }

    // ----------------------------------------------------------------
    // local_stream_socket::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        corosio::local_endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        bool stop_now = token.stop_possible() && token.stop_requested();
        if (stop_now)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (ec)
                    *ec = capy::error::canceled;
                return dispatch_coro(ex, std::move(cont));
            }
            conn_.addrlen = to_sockaddr(ep, conn_.addr);
            conn_.prepare(
                std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this),
                ep, &remote_endpoint_, nullptr, token);
            conn_.cancelled.store(true, std::memory_order_release);
            sched_->work_started_for_io();
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }

        // A speculative ::connect would leave the fd in EINPROGRESS and
        // a subsequent IORING_OP_CONNECT would see EALREADY — avoid.
        conn_.addrlen         = to_sockaddr(ep, conn_.addr);
        conn_.local_state_out = &local_endpoint_state_;
        conn_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), ep,
            &remote_endpoint_, nullptr, token);
        sched_->work_started_for_io();
        if (conn_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &conn_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        int poll_flags = 0;
        switch (w)
        {
        case wait_type::read:
            poll_flags = POLLIN;
            break;
        case wait_type::write:
            poll_flags = POLLOUT;
            break;
        case wait_type::error:
            poll_flags = POLLPRI | POLLERR | POLLHUP;
            break;
        }
        wait_op_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), poll_flags,
            token);
        sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wait_op_);
        return std::noop_coroutine();
    }

    std::error_code
    shutdown(local_stream_socket::shutdown_type what) noexcept override
    {
        if (::shutdown(fd_, static_cast<int>(what)) != 0)
            return make_err(errno);
        return {};
    }

    // native_handle / is_open / set_option / get_option / local_endpoint
    // are inherited from native_socket_base.

    native_handle_type release_socket() noexcept override
    {
        // Flush while the fd is still open so the kernel resolves
        // pending SQEs before the caller can close and recycle the
        // number (same reasoning as close_socket).
        // A connect completing after this belongs to the descriptor
        // the caller takes; see close_socket().
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
            sched_->flush_after_cancel(fd_, {&rd_, &wr_, &conn_, &wait_op_});
        int fd           = fd_;
        fd_              = -1;
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
        return fd;
    }

    void cancel() noexcept override
    {
        if (fd_ >= 0)
            sched_->cancel_ops({&rd_, &wr_, &conn_, &wait_op_});
    }

    /// Cancel in-flight ops, close the fd, and reset cached endpoints.
    /// Called by the service on close()/teardown.
    void close_socket() noexcept
    {
        // A connect completing after this must not write endpoints into
        // a closed impl that may be recycled.
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
        {
            sched_->flush_after_cancel(fd_, {&rd_, &wr_, &conn_, &wait_op_});
            ::close(fd_);
            fd_ = -1;
        }
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_release);
    }

    /// Recycle into the owning service's pool. See
    /// uring_tcp_socket::retire() for why this is out-of-line.
    void retire() noexcept override;

    /** Reset op slots, cached endpoints, and the speculation hint for
        recycling. See uring_tcp_socket::reuse() for the rationale.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        // A connect completing on another thread while the socket closed
        // can still have written these.
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
        remote_endpoint_state_.store(
            endpoint_state::unresolved, std::memory_order_relaxed);
        BOOST_COROSIO_ASSERT(!rd_.stop_cb);
        BOOST_COROSIO_ASSERT(!wr_.stop_cb);
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
        spec_.reset();
    }

    corosio::local_endpoint remote_endpoint() const noexcept override
    {
        auto const st = remote_endpoint_state_.load(std::memory_order_acquire);
        if (st == endpoint_state::resolved || st == endpoint_state::unresolved)
            return remote_endpoint_;
        return resolve_lazy_endpoint(
            remote_endpoint_state_, remote_endpoint_, fd_, &::getpeername);
    }
};

/** Unix domain stream socket service for io_uring.

    Owns all `uring_local_stream_socket` implementations for an
    `io_context`. Satisfies the `local_stream_service` interface so the
    generic `local_stream_socket` front-end can call `open_socket` and
    `assign_socket` transparently.

    Socket impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_local_stream_service final
    : public uring_socket_service_base<
          uring_local_stream_service,
          local_stream_service,
          uring_local_stream_socket>
{
    using base_service = uring_socket_service_base<
        uring_local_stream_service,
        local_stream_service,
        uring_local_stream_socket>;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = local_stream_service;

    /** Construct the local stream service.

        @param ctx The owning execution context. The io_uring scheduler
            must already be registered.
    */
    explicit uring_local_stream_service(capy::execution_context& ctx)
        : base_service(ctx)
    {
    }

    // construct / destroy / shutdown / close / scheduler() are inherited
    // from uring_socket_service_base.

    /** Open an AF_UNIX stream socket and associate it with an impl.

        Creates a non-blocking, close-on-exec socket via `socket(2)`.
        `family` is always `AF_UNIX` for local stream sockets.

        @param impl     The socket implementation to initialise.
        @param family   Address family (`AF_UNIX`).
        @param type     Socket type (`SOCK_STREAM`).
        @param protocol Protocol number (typically 0).
        @return Error code on failure, empty on success.
    */
    std::error_code open_socket(
        local_stream_socket::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& sock = static_cast<uring_local_stream_socket&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (sock.fd_ >= 0)
            sock.close_socket();
        // LCOV_EXCL_STOP
        sock.fd_ = fd;
        sock.family_ = AF_UNIX;
        return {};
    }

    /** Adopt a pre-created fd into an impl (e.g. from `socketpair`).

        Takes ownership of `fd` on success; the caller retains ownership
        on failure.

        @param impl The socket implementation to assign to.
        @param fd   A valid, open, non-blocking AF_UNIX stream fd.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        local_stream_socket::implementation& impl,
        native_handle_type fd) override
    {
        auto& sock = static_cast<uring_local_stream_socket&>(impl);
        int nfd    = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_STREAM, false))
            return ec;

        sock.fd_ = nfd;
        sock.family_ = AF_UNIX;

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            sock.set_local_endpoint(
                sockaddr_to_local_endpoint(local, local_len));
        else
            sock.set_local_endpoint(corosio::local_endpoint{});

        sockaddr_storage remote{};
        socklen_t remote_len = sizeof(remote);
        if (::getpeername(
                sock.fd_, reinterpret_cast<sockaddr*>(&remote), &remote_len) ==
            0)
            sock.remote_endpoint_ =
                sockaddr_to_local_endpoint(remote, remote_len);
        sock.remote_endpoint_state_.store(
            uring_local_stream_socket::endpoint_state::resolved,
            std::memory_order_release);

        return {};
    }

    /** Wrap an already-accepted fd as a new socket impl.

        Called by the acceptor service after `accept(2)` returns a
        connected fd. Marks both endpoints `lazy_pending` for
        first-access resolution.

        @param fd Accepted file descriptor (must be non-blocking).
        @return Raw pointer to the registered impl.
    */
    uring_local_stream_socket* adopt_fd(int fd)
    {
        auto* p    = this->acquire_impl();
        p->fd_     = fd;
        p->family_ = AF_UNIX;
        p->mark_local_endpoint_lazy();
        p->remote_endpoint_state_.store(
            uring_local_stream_socket::endpoint_state::lazy_pending,
            std::memory_order_release);
        return p;
    }
};

inline void
uring_local_stream_socket::retire() noexcept
{
    svc_->pool_.recycle(this);
}

/** Local-stream (Unix domain) acceptor for io_uring.

    Inherits all multishot machinery (parked-fd queue, waiter queue,
    descriptor release, CQE drain on destruction) from
    `uring_multishot_acceptor_base`. Adds only the `accept()`
    override and the `adopt_thunk` static that wraps an accepted fd
    via `uring_local_stream_service::adopt_fd`.
*/
class BOOST_COROSIO_DECL uring_local_stream_acceptor final
    : public uring_multishot_acceptor_base<
          uring_local_stream_acceptor,
          local_stream_acceptor::implementation,
          corosio::local_endpoint,
          uring_local_stream_service,
          uring_local_stream_acceptor_service>
{
    friend uring_local_stream_acceptor_service;

    using base_type = uring_multishot_acceptor_base<
        uring_local_stream_acceptor,
        local_stream_acceptor::implementation,
        corosio::local_endpoint,
        uring_local_stream_service,
        uring_local_stream_acceptor_service>;

    // Error-wait slot. See uring_tcp_acceptor::wait_op_.
    uring_wait_op wait_op_;

public:
    explicit uring_local_stream_acceptor(
        uring_local_stream_acceptor_service& svc,
        uring_scheduler& sched,
        uring_local_stream_service& peer_svc) noexcept
        : base_type(svc, sched, peer_svc)
    {
    }

    /** Extend the base reset with this acceptor's own `wait_op_` slot.

        @pre refs_ == 0, no wait in flight (see base_type::reuse()).
    */
    void reuse() noexcept
    {
        base_type::reuse();
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
    }

    /// Cancel this acceptor's readiness wait, if one is in flight.
    void cancel_wait_op() noexcept
    {
        wait_op_.request_cancel();
        if (this->fd_ >= 0)
            this->sched_->cancel_ops({&wait_op_});
    }

    std::coroutine_handle<> accept(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token token,
        std::error_code* ec,
        io_object::implementation** impl_out) override
    {
        return base_type::dispatch_or_queue(
            std::move(cont), ex, token, ec, impl_out);
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        // Closed-object contract: complete with bad_file_descriptor
        // instead of parking a waiter no accept machinery will signal.
        if (this->fd_ < 0)
        {
            auto* op   = this->acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = EBADF;
            this->sched_->post(op);
            return std::noop_coroutine();
        }
        // A live arming drains the kernel queue as connections
        // arrive, so a poll on the listener would miss them; read
        // waits complete from the delivery queue.
        if (w == wait_type::read)
        {
            this->park_read_wait(std::move(cont), ex, token, ec);
            return std::noop_coroutine();
        }
        // Writability carries no meaning for a listening socket;
        // fail uniformly instead of never completing.
        if (w == wait_type::write)
        {
            auto* op   = this->acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = ENOTSUP;
            this->sched_->post(op);
            return std::noop_coroutine();
        }
        // Errors are not consumed by the accept machinery, so the
        // error wait still polls the descriptor.
        wait_op_.prepare(
            std::move(cont), ex, ec, this->fd_, this->sched_, detail::object_ref(this),
            POLLPRI | POLLERR | POLLHUP, token);
        this->sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            this->sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*this->sched_, &wait_op_);
        return std::noop_coroutine();
    }

    static io_object::implementation* adopt_thunk(
        void* peer_service,
        int fd) noexcept
    {
        auto* svc = static_cast<uring_local_stream_service*>(peer_service);
        return svc->adopt_fd(fd);
    }
};

/** Unix domain stream acceptor service for io_uring.

    Owns all `uring_local_stream_acceptor` implementations for an
    `io_context`. Satisfies the `local_stream_acceptor_service` interface
    so the generic `local_stream_acceptor` front-end can call
    `open_acceptor_socket`, `bind_acceptor`, and `listen_acceptor`
    transparently.

    Acceptor impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_local_stream_acceptor_service final
    : public local_stream_acceptor_service
{
    template<class, class, class, class, class>
    friend class uring_multishot_acceptor_base;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = local_stream_acceptor_service;

    /** Construct the local stream acceptor service.

        @param ctx The owning execution context. Both the io_uring scheduler
            and the local stream socket service must already be registered.
    */
    explicit uring_local_stream_acceptor_service(capy::execution_context& ctx)
        : sched_(&ctx.use_service<uring_scheduler>())
        , peer_svc_(&ctx.use_service<uring_local_stream_service>())
    {
    }

    void shutdown() override
    {
        // See uring_tcp_acceptor_service::shutdown() for the ordering
        // rationale.
        std::vector<uring_local_stream_acceptor*> live;
        pool_.shutdown(
            [&](uring_local_stream_acceptor* a)
            {
                acquire(a);
                live.push_back(a);
            });
        for (auto* a : live)
        {
            a->abort_all();
            release(a);
        }
    }

    io_object::implementation* construct() override
    {
        return acquire_impl();
    }

    void destroy(io_object::implementation* p) override
    {
        if (!p)
            return;
        release(static_cast<uring_local_stream_acceptor*>(p));
    }

    // Close the fd eagerly when local_stream_acceptor::close() is called,
    // before destroy() drops the service's reference and recycling runs.
    void close(io_object::handle& h) override
    {
        auto* acc = static_cast<uring_local_stream_acceptor*>(h.get());
        if (acc && acc->fd_ >= 0)
        {
            // See uring_tcp_acceptor_service::close.
            acc->flush_listener();
            ::close(acc->fd_);
            acc->fd_             = -1;
            acc->set_family(AF_UNSPEC);
            acc->local_endpoint_ = corosio::local_endpoint{};
        }
    }

    /** Create a non-blocking, close-on-exec AF_UNIX socket for accepting.

        @param impl     The acceptor implementation to initialise.
        @param family   Address family (`AF_UNIX`).
        @param type     Socket type (`SOCK_STREAM`).
        @param protocol Protocol number (typically 0).
        @return Error code on failure, empty on success.
    */
    std::error_code open_acceptor_socket(
        local_stream_acceptor::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& acc = static_cast<uring_local_stream_acceptor&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (acc.fd_ >= 0)
        {
            acc.flush_listener();
            ::close(acc.fd_);
        }
        // LCOV_EXCL_STOP
        acc.fd_ = fd;
        acc.set_family(AF_UNIX);
        return {};
    }

    /** Adopt an already-listening descriptor.

        @param impl The acceptor implementation to assign to.
        @param fd   The native socket to adopt.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        local_stream_acceptor::implementation& impl,
        native_handle_type fd) override
    {
        auto& acc = static_cast<uring_local_stream_acceptor&>(impl);
        int nfd   = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_STREAM, false))
            return ec;

        acc.adopt_listening_fd(nfd);
        acc.set_family(AF_UNIX);

        acc.local_endpoint_ = corosio::local_endpoint{};
        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                nfd, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            acc.local_endpoint_ = sockaddr_to_local_endpoint(local, local_len);

        return {};
    }

    /** Bind an open acceptor and capture the local endpoint.

        @param impl The acceptor implementation to bind.
        @param ep   The local endpoint (path) to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code bind_acceptor(
        local_stream_acceptor::implementation& impl,
        corosio::local_endpoint ep) override
    {
        auto& acc = static_cast<uring_local_stream_acceptor&>(impl);
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(acc.fd_, reinterpret_cast<sockaddr*>(&addr), len) < 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                acc.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            acc.local_endpoint_ = sockaddr_to_local_endpoint(local, local_len);
        return {};
    }

    /** Start listening.

        Connections wait in the kernel backlog until an accept asks
        for one.

        @param impl    The acceptor implementation to listen on.
        @param backlog Maximum pending-connection queue length.
        @return Error code on failure, empty on success.
    */
    std::error_code listen_acceptor(
        local_stream_acceptor::implementation& impl, int backlog) override
    {
        auto& acc = static_cast<uring_local_stream_acceptor&>(impl);
        if (::listen(acc.fd_, backlog) < 0)
            return make_err(errno);
        acc.prepare_listen();
        return {};
    }

    /// Return the scheduler used by acceptors created by this service.
    uring_scheduler& scheduler() noexcept
    {
        return *sched_;
    }

private:
    /// Pop a recycled impl or news one, with the service reference held.
    uring_local_stream_acceptor* acquire_impl()
    {
        return pool_.acquire(*this, *sched_, *peer_svc_);
    }

    uring_scheduler* sched_;
    uring_local_stream_service* peer_svc_;
    object_pool<uring_local_stream_acceptor> pool_;
};

/** UDP socket implementation for io_uring.

    Implements `udp_socket::implementation` using a proactor model:
    send_to, recv_from, send, recv, and connect operations are submitted
    to the kernel via `uring_submit_op` and complete through the ring's
    CQE path.

    The service holds one intrusive reference for as long as the impl
    is live; in-flight ops hold an additional `object_ref_` keepalive so
    the kernel's user-data pointer remains valid until the CQE arrives.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe. One send and one recv may be in flight
    simultaneously, but two sends or two recvs must not overlap.
*/
class BOOST_COROSIO_DECL uring_udp_socket final
    : public native_socket_base<
          uring_udp_socket,
          udp_socket::implementation,
          corosio::endpoint>
    , public intrusive_list<uring_udp_socket>::node
{
    friend uring_udp_service;

    uring_scheduler* sched_ = nullptr;
    uring_udp_service* svc_ = nullptr;

    // fd_ and local_endpoint_ live in native_socket_base, which also
    // provides native_handle/is_open/set_option/get_option/local_endpoint.
    corosio::endpoint remote_endpoint_;

    // Per-fd op slots — embedded to eliminate per-call heap allocation.
    // Single-pending invariant per slot.
    uring_connect_op conn_;
    uring_dgram_send_op send_;
    uring_dgram_recv_op recv_;
    uring_wait_op wait_op_;

    mutable detail::speculative_state spec_;

public:
    /** Construct with service and scheduler references.

        Both refs must outlive this socket.

        @param svc   The owning service.
        @param sched The io_uring scheduler owned by the context.
    */
    explicit uring_udp_socket(
        uring_udp_service& svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , svc_(&svc)
    {
    }

    ~uring_udp_socket() override
    {
        if (fd_ >= 0)
            ::close(
                fd_); // LCOV_EXCL_LINE backstop: close_socket() clears fd_ before destroy
    }

    // ----------------------------------------------------------------
    // udp_socket::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> send_to(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        endpoint dest,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(dest, addr);
        return submit_send(
            std::move(cont), ex, buf, len, addr, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> recv_from(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        endpoint* source,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return submit_recv(
            std::move(cont), ex, buf, source != nullptr, source, flags, token, ec,
            bytes_out);
    }

    std::coroutine_handle<> send(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        sockaddr_storage empty{};
        return submit_send(
            std::move(cont), ex, buf, 0, empty, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> recv(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return submit_recv(
            std::move(cont), ex, buf, false, nullptr, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        bool stop_now = token.stop_possible() && token.stop_requested();
        if (stop_now)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (ec)
                    *ec = capy::error::canceled;
                return dispatch_coro(ex, std::move(cont));
            }
            conn_.addrlen = to_sockaddr(ep, this->native_family(), conn_.addr);
            conn_.prepare(
                std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this),
                ep, &remote_endpoint_, nullptr, token);
            conn_.cancelled.store(true, std::memory_order_release);
            sched_->work_started_for_io();
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }

        // io_uring's IORING_OP_CONNECT re-invokes connect(2) internally;
        // a prior speculative ::connect would leave EINPROGRESS → EALREADY.
        conn_.addrlen = to_sockaddr(ep, this->native_family(), conn_.addr);
        conn_.local_state_out = &local_endpoint_state_;
        conn_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), ep,
            &remote_endpoint_, nullptr, token);
        sched_->work_started_for_io();
        if (conn_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &conn_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        int poll_flags = 0;
        switch (w)
        {
        case wait_type::read:
            poll_flags = POLLIN;
            break;
        case wait_type::write:
            poll_flags = POLLOUT;
            break;
        case wait_type::error:
            poll_flags = POLLPRI | POLLERR | POLLHUP;
            break;
        }
        wait_op_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), poll_flags,
            token);
        sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wait_op_);
        return std::noop_coroutine();
    }

    // native_handle / is_open / set_option / get_option / local_endpoint
    // are inherited from native_socket_base.

    std::error_code shutdown(udp_socket::shutdown_type what) noexcept override
    {
        if (::shutdown(fd_, static_cast<int>(what)) != 0)
            return make_err(errno);
        return {};
    }

    native_handle_type release_socket() noexcept override
    {
        // Flush while the fd is still open so the kernel resolves
        // pending SQEs before the caller can close and recycle the
        // number (same reasoning as close_socket).
        // A connect completing after this belongs to the descriptor
        // the caller takes; see close_socket().
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
            sched_->flush_after_cancel(
                fd_, {&conn_, &send_, &recv_, &wait_op_});
        int fd           = fd_;
        fd_              = -1;
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = endpoint{};
        return fd;
    }

    void cancel() noexcept override
    {
        if (fd_ >= 0)
            sched_->cancel_ops({&conn_, &send_, &recv_, &wait_op_});
    }

    /// Cancel in-flight ops, close the fd, and reset cached endpoints.
    /// Called by the service on close()/teardown.
    void close_socket() noexcept
    {
        // A connect completing after this must not write endpoints into
        // a closed impl that may be recycled.
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
        {
            sched_->flush_after_cancel(
                fd_, {&conn_, &send_, &recv_, &wait_op_});
            ::close(fd_);
            fd_ = -1;
        }
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = endpoint{};
    }

    /// Recycle into the owning service's pool. See
    /// uring_tcp_socket::retire() for why this is out-of-line.
    void retire() noexcept override;

    /** Reset op slots, cached endpoints, the speculation hint, and
        `family_` for recycling. `family_` is set by `open_socket()`/
        `assign_socket()`, not by this reset, so resetting it to
        `AF_UNSPEC` here is defensive — it guards any future entry
        path that constructs a usable socket without going through
        either of those.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        // A connect completing on another thread while the socket closed
        // can still have written these.
        this->reset_local_endpoint();
        remote_endpoint_ = endpoint{};
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        BOOST_COROSIO_ASSERT(!send_.stop_cb);
        BOOST_COROSIO_ASSERT(!recv_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
        family_ = AF_UNSPEC;
        spec_.reset();
    }

    endpoint remote_endpoint() const noexcept override
    {
        return remote_endpoint_;
    }

private:
    std::coroutine_handle<> submit_send(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        socklen_t dest_len,
        sockaddr_storage const& dest_storage,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes)
    {
        iovec iovecs[uring_max_iov];
        int iovec_count = copy_to_iovec(buffers, iovecs);
        bool stop_now   = token.stop_possible() && token.stop_requested();

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = stop_now;
        if (!have_sync_res && spec_.may_speculate_write())
        {
            msghdr msg{};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
            sockaddr_storage dest_copy = dest_storage;
            if (dest_len > 0)
            {
                msg.msg_name    = &dest_copy;
                msg.msg_namelen = dest_len;
            }
            int native_flags = to_native_msg_flags(flags) | MSG_NOSIGNAL;
            do
            {
                n = ::sendmsg(fd_, &msg, native_flags);
            }
            while (n < 0 && errno == EINTR);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
            }
            else
            {
                spec_.on_write_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                return dispatch_coro(ex, std::move(cont));
            }
            send_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, dest_len,
                dest_storage, to_native_msg_flags(flags), token);
            if (stop_now)
                send_.cancelled.store(true, std::memory_order_release);
            else
                send_.res = (n < 0) ? -err : static_cast<int>(n);
            sched_->work_started_for_io();
            sched_->post_deferred(&send_);
            return std::noop_coroutine();
        }

        send_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, dest_len,
            dest_storage, to_native_msg_flags(flags), token);
        sched_->work_started_for_io();
        if (send_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&send_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &send_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> submit_recv(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        bool want_source,
        corosio::endpoint* source_out,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes)
    {
        iovec iovecs[uring_max_iov];
        int iovec_count = copy_to_iovec(buffers, iovecs);
        bool stop_now   = token.stop_possible() && token.stop_requested();

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = stop_now;
        sockaddr_storage src_storage{};
        socklen_t src_namelen = 0;
        if (!have_sync_res && spec_.may_speculate_read())
        {
            msghdr msg{};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
            if (want_source)
            {
                msg.msg_name    = &src_storage;
                msg.msg_namelen = sizeof(src_storage);
            }
            int native_flags = to_native_msg_flags(flags);
            do
            {
                n = ::recvmsg(fd_, &msg, native_flags);
            }
            while (n < 0 && errno == EINTR);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
                src_namelen = (n >= 0) ? msg.msg_namelen : 0;
            }
            else
            {
                spec_.on_read_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                if (!stop_now && n >= 0 && want_source && source_out)
                    *source_out = sockaddr_to_endpoint(src_storage);
                return dispatch_coro(ex, std::move(cont));
            }
            recv_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count,
                source_out, want_source ? &write_ip_source : nullptr,
                to_native_msg_flags(flags), token);
            if (stop_now)
            {
                recv_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                recv_.res = (n < 0) ? -err : static_cast<int>(n);
                if (n >= 0 && want_source)
                {
                    recv_.source_storage  = src_storage;
                    recv_.msg.msg_namelen = src_namelen;
                }
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&recv_);
            return std::noop_coroutine();
        }

        recv_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, source_out,
            want_source ? &write_ip_source : nullptr,
            to_native_msg_flags(flags), token);
        sched_->work_started_for_io();
        if (recv_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&recv_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &recv_);
        return std::noop_coroutine();
    }

    static void write_ip_source(
        void* ctx, sockaddr_storage const& s, socklen_t /*len*/) noexcept
    {
        if (auto* out = static_cast<corosio::endpoint*>(ctx))
            *out = sockaddr_to_endpoint(s);
    }
};

/** UDP socket service for io_uring.

    Owns all `uring_udp_socket` implementations for an `io_context`.
    Satisfies the `udp_service` interface so the generic `udp_socket`
    front-end can call `open_datagram_socket` and `bind_datagram`
    transparently.

    Socket impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_udp_service final
    : public uring_socket_service_base<
          uring_udp_service,
          udp_service,
          uring_udp_socket>
{
    using base_service = uring_socket_service_base<
        uring_udp_service,
        udp_service,
        uring_udp_socket>;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = udp_service;

    /** Construct the UDP service.

        @param ctx The owning execution context. The io_uring scheduler
            must already be registered.
    */
    explicit uring_udp_service(capy::execution_context& ctx) : base_service(ctx)
    {
    }

    // construct / destroy / shutdown / close / scheduler() are inherited
    // from uring_socket_service_base.

    /** Open a datagram socket and associate it with an impl.

        Creates a non-blocking, close-on-exec socket via `socket(2)`.

        @param impl     The socket implementation to initialise.
        @param family   Address family (e.g. `AF_INET`, `AF_INET6`).
        @param type     Socket type (`SOCK_DGRAM`).
        @param protocol Protocol number (`IPPROTO_UDP`).
        @return Error code on failure, empty on success.
    */
    std::error_code open_datagram_socket(
        udp_socket::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& sock = static_cast<uring_udp_socket&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (sock.fd_ >= 0)
            sock.close_socket();
        // LCOV_EXCL_STOP
        sock.fd_     = fd;
        sock.family_ = family;
        if (family == AF_INET6)
        {
            int one = 1;
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        }
        return {};
    }

    /** Adopt a pre-created fd into an impl.

        Takes ownership of `fd` on success; the caller retains
        ownership on failure.

        @param impl The socket implementation to assign to.
        @param fd   A valid, open, non-blocking IP datagram fd.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        udp_socket::implementation& impl, native_handle_type fd) override
    {
        auto& sock = static_cast<uring_udp_socket&>(impl);
        int nfd    = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_DGRAM, true))
            return ec;

        sock.fd_ = nfd;

        sock.reset_local_endpoint();
        sock.remote_endpoint_ = endpoint{};

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
        {
            sock.set_local_endpoint(sockaddr_to_endpoint(local));
            sock.family_ = local.ss_family;
        }

        sockaddr_storage remote{};
        socklen_t remote_len = sizeof(remote);
        if (::getpeername(
                sock.fd_, reinterpret_cast<sockaddr*>(&remote), &remote_len) ==
            0)
            sock.remote_endpoint_ = sockaddr_to_endpoint(remote);

        return {};
    }

    /** Bind the socket and capture the local endpoint via `getsockname`.

        @param impl The socket implementation to bind.
        @param ep   The local endpoint to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code
    bind_datagram(udp_socket::implementation& impl, endpoint ep) override
    {
        auto& sock = static_cast<uring_udp_socket&>(impl);
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(sock.fd_, reinterpret_cast<sockaddr*>(&addr), len) < 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            sock.set_local_endpoint(sockaddr_to_endpoint(local));
        else
            sock.set_local_endpoint(endpoint{});
        return {};
    }
};

inline void
uring_udp_socket::retire() noexcept
{
    svc_->pool_.recycle(this);
}

/** Unix domain datagram socket implementation for io_uring.

    Implements `local_datagram_socket::implementation` using a proactor
    model: send_to, recv_from, send, recv, and connect operations are
    submitted to the kernel via `uring_submit_op` and complete through
    the ring's CQE path.

    The service holds one intrusive reference for as long as the impl
    is live; in-flight ops hold an additional `object_ref_` keepalive so
    the kernel's user-data pointer remains valid until the CQE arrives.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe. One send and one recv may be in flight
    simultaneously, but two sends or two recvs must not overlap.
*/
class BOOST_COROSIO_DECL uring_local_datagram_socket final
    : public native_socket_base<
          uring_local_datagram_socket,
          local_datagram_socket::implementation,
          corosio::local_endpoint>
    , public intrusive_list<uring_local_datagram_socket>::node
{
    friend uring_local_datagram_service;

    uring_scheduler* sched_               = nullptr;
    uring_local_datagram_service* svc_    = nullptr;

    // fd_ and local_endpoint_ live in native_socket_base, which also
    // provides native_handle/is_open/set_option/get_option/local_endpoint.
    corosio::local_endpoint remote_endpoint_;

    // Per-fd op slots — embedded to eliminate per-call heap allocation.
    // Single-pending invariant per slot.
    uring_local_connect_op conn_;
    uring_dgram_send_op send_;
    uring_dgram_recv_op recv_;
    uring_wait_op wait_op_;

    mutable detail::speculative_state spec_;

public:
    /** Construct with service and scheduler references.

        Both refs must outlive this socket.

        @param svc   The owning service.
        @param sched The io_uring scheduler owned by the context.
    */
    explicit uring_local_datagram_socket(
        uring_local_datagram_service& svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , svc_(&svc)
    {
    }

    ~uring_local_datagram_socket() override
    {
        if (fd_ >= 0)
            ::close(
                fd_); // LCOV_EXCL_LINE backstop: close_socket() clears fd_ before destroy
    }

    // ----------------------------------------------------------------
    // local_datagram_socket::implementation
    // ----------------------------------------------------------------

    std::coroutine_handle<> send_to(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        corosio::local_endpoint dest,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(dest, addr);
        return submit_send(
            std::move(cont), ex, buf, len, addr, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> recv_from(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        corosio::local_endpoint* source,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return submit_recv(
            std::move(cont), ex, buf, source != nullptr, source, flags, token, ec,
            bytes_out);
    }

    std::coroutine_handle<> send(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        sockaddr_storage empty{};
        return submit_send(
            std::move(cont), ex, buf, 0, empty, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> recv(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return submit_recv(
            std::move(cont), ex, buf, false, nullptr, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        corosio::local_endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        bool stop_now = token.stop_possible() && token.stop_requested();
        if (stop_now)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (ec)
                    *ec = capy::error::canceled;
                return dispatch_coro(ex, std::move(cont));
            }
            conn_.addrlen = to_sockaddr(ep, conn_.addr);
            conn_.prepare(
                std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this),
                ep, &remote_endpoint_, nullptr, token);
            conn_.cancelled.store(true, std::memory_order_release);
            sched_->work_started_for_io();
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }

        // io_uring's IORING_OP_CONNECT re-invokes connect(2) internally;
        // a prior speculative ::connect would leave EINPROGRESS → EALREADY.
        conn_.addrlen         = to_sockaddr(ep, conn_.addr);
        conn_.local_state_out = &local_endpoint_state_;
        conn_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), ep,
            &remote_endpoint_, nullptr, token);
        sched_->work_started_for_io();
        if (conn_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&conn_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &conn_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        int poll_flags = 0;
        switch (w)
        {
        case wait_type::read:
            poll_flags = POLLIN;
            break;
        case wait_type::write:
            poll_flags = POLLOUT;
            break;
        case wait_type::error:
            poll_flags = POLLPRI | POLLERR | POLLHUP;
            break;
        }
        wait_op_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this), poll_flags,
            token);
        sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wait_op_);
        return std::noop_coroutine();
    }

    std::error_code
    shutdown(local_datagram_socket::shutdown_type what) noexcept override
    {
        if (::shutdown(fd_, static_cast<int>(what)) != 0)
            return make_err(errno);
        return {};
    }

    // native_handle / is_open / set_option / get_option / local_endpoint
    // are inherited from native_socket_base.

    native_handle_type release_socket() noexcept override
    {
        // Flush while the fd is still open so the kernel resolves
        // pending SQEs before the caller can close and recycle the
        // number (same reasoning as close_socket).
        // A connect completing after this belongs to the descriptor
        // the caller takes; see close_socket().
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
            sched_->flush_after_cancel(
                fd_, {&conn_, &send_, &recv_, &wait_op_});
        int fd           = fd_;
        fd_              = -1;
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
        return fd;
    }

    void cancel() noexcept override
    {
        if (fd_ >= 0)
            sched_->cancel_ops({&conn_, &send_, &recv_, &wait_op_});
    }

    /// Cancel in-flight ops, close the fd, and reset cached endpoints.
    /// Called by the service on close()/teardown.
    void close_socket() noexcept
    {
        // A connect completing after this must not write endpoints into
        // a closed impl that may be recycled.
        conn_.request_cancel();
        wait_op_.request_cancel();
        if (fd_ >= 0)
        {
            sched_->flush_after_cancel(
                fd_, {&conn_, &send_, &recv_, &wait_op_});
            ::close(fd_);
            fd_ = -1;
        }
        family_          = AF_UNSPEC;
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
    }

    /// Recycle into the owning service's pool. See
    /// uring_tcp_socket::retire() for why this is out-of-line.
    void retire() noexcept override;

    /** Reset op slots, cached endpoints, and the speculation hint for
        recycling. See uring_tcp_socket::reuse() for the rationale.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        // A connect completing on another thread while the socket closed
        // can still have written these.
        this->reset_local_endpoint();
        remote_endpoint_ = corosio::local_endpoint{};
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        BOOST_COROSIO_ASSERT(!send_.stop_cb);
        BOOST_COROSIO_ASSERT(!recv_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
        spec_.reset();
    }

    corosio::local_endpoint remote_endpoint() const noexcept override
    {
        return remote_endpoint_;
    }

    // LCOV_EXCL_START: the public bind routes through the
    // service's bind_socket; nothing calls the implementation
    // interface's bind on this backend.
    std::error_code bind(corosio::local_endpoint ep) noexcept override
    {
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), len) != 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            this->set_local_endpoint(
                sockaddr_to_local_endpoint(local, local_len));
        else
            this->set_local_endpoint(corosio::local_endpoint{});
        return {};
    }
    // LCOV_EXCL_STOP

private:
    std::coroutine_handle<> submit_send(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        socklen_t dest_len,
        sockaddr_storage const& dest_storage,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes)
    {
        iovec iovecs[uring_max_iov];
        int iovec_count = copy_to_iovec(buffers, iovecs);
        bool stop_now   = token.stop_possible() && token.stop_requested();

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = stop_now;
        if (!have_sync_res && spec_.may_speculate_write())
        {
            msghdr msg{};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
            sockaddr_storage dest_copy = dest_storage;
            if (dest_len > 0)
            {
                msg.msg_name    = &dest_copy;
                msg.msg_namelen = dest_len;
            }
            int native_flags = to_native_msg_flags(flags) | MSG_NOSIGNAL;
            do
            {
                n = ::sendmsg(fd_, &msg, native_flags);
            }
            while (n < 0 && errno == EINTR);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
            }
            else
            {
                spec_.on_write_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                return dispatch_coro(ex, std::move(cont));
            }
            send_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count, dest_len,
                dest_storage, to_native_msg_flags(flags), token);
            if (stop_now)
                send_.cancelled.store(true, std::memory_order_release);
            else
                send_.res = (n < 0) ? -err : static_cast<int>(n);
            sched_->work_started_for_io();
            sched_->post_deferred(&send_);
            return std::noop_coroutine();
        }

        send_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, dest_len,
            dest_storage, to_native_msg_flags(flags), token);
        sched_->work_started_for_io();
        if (send_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&send_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &send_);
        return std::noop_coroutine();
    }

    std::coroutine_handle<> submit_recv(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buffers,
        bool want_source,
        corosio::local_endpoint* source_out,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes)
    {
        iovec iovecs[uring_max_iov];
        int iovec_count = copy_to_iovec(buffers, iovecs);
        bool stop_now   = token.stop_possible() && token.stop_requested();

        ssize_t n          = 0;
        int err            = 0;
        bool have_sync_res = stop_now;
        sockaddr_storage src_storage{};
        socklen_t src_namelen = 0;
        if (!have_sync_res && spec_.may_speculate_read())
        {
            msghdr msg{};
            msg.msg_iov    = iovecs;
            msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iovec_count);
            if (want_source)
            {
                msg.msg_name    = &src_storage;
                msg.msg_namelen = sizeof(src_storage);
            }
            int native_flags = to_native_msg_flags(flags);
            do
            {
                n = ::recvmsg(fd_, &msg, native_flags);
            }
            while (n < 0 && errno == EINTR);
            if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            {
                have_sync_res = true;
                if (n < 0)
                    err = errno;
                src_namelen = (n >= 0) ? msg.msg_namelen : 0;
            }
            else
            {
                spec_.on_read_exhausted();
            }
        }

        if (have_sync_res)
        {
            if (sched_->try_consume_inline_budget())
            {
                decode_results(
                    ec, bytes, stop_now,
                    err ? make_err(err) : std::error_code{},
                    /*is_read=*/false, n < 0 ? 0u : static_cast<std::size_t>(n),
                    /*empty_buffer=*/false);
                if (!stop_now && n >= 0 && want_source && source_out)
                    *source_out =
                        sockaddr_to_local_endpoint(src_storage, src_namelen);
                return dispatch_coro(ex, std::move(cont));
            }
            recv_.prepare_iov(
                std::move(cont), ex, ec, bytes, fd_, sched_,
                detail::object_ref(this), &spec_, iovecs, iovec_count,
                source_out, want_source ? &write_local_source : nullptr,
                to_native_msg_flags(flags), token);
            if (stop_now)
            {
                recv_.cancelled.store(true, std::memory_order_release);
            }
            else
            {
                recv_.res = (n < 0) ? -err : static_cast<int>(n);
                if (n >= 0 && want_source)
                {
                    recv_.source_storage  = src_storage;
                    recv_.msg.msg_namelen = src_namelen;
                }
            }
            sched_->work_started_for_io();
            sched_->post_deferred(&recv_);
            return std::noop_coroutine();
        }

        recv_.prepare_iov(
            std::move(cont), ex, ec, bytes, fd_, sched_,
            detail::object_ref(this), &spec_, iovecs, iovec_count, source_out,
            want_source ? &write_local_source : nullptr,
            to_native_msg_flags(flags), token);
        sched_->work_started_for_io();
        if (recv_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&recv_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &recv_);
        return std::noop_coroutine();
    }

    static void write_local_source(
        void* ctx, sockaddr_storage const& s, socklen_t len) noexcept
    {
        if (auto* out = static_cast<corosio::local_endpoint*>(ctx))
            *out = sockaddr_to_local_endpoint(s, len);
    }
};

/** Unix domain datagram socket service for io_uring.

    Owns all `uring_local_datagram_socket` implementations for an
    `io_context`. Satisfies the `local_datagram_service` interface so the
    generic `local_datagram_socket` front-end can call `open_socket` and
    `bind_socket` transparently.

    Socket impls live in the service's `object_pool`. `construct()`
    hands out a pooled impl with one reference already held; `destroy()`
    releases it, and `retire()` recycles it onto the free list
    instead of freeing it.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_local_datagram_service final
    : public uring_socket_service_base<
          uring_local_datagram_service,
          local_datagram_service,
          uring_local_datagram_socket>
{
    using base_service = uring_socket_service_base<
        uring_local_datagram_service,
        local_datagram_service,
        uring_local_datagram_socket>;

public:
    /// Identifies this service for `execution_context` lookup.
    using key_type = local_datagram_service;

    /** Construct the local datagram service.

        @param ctx The owning execution context. The io_uring scheduler
            must already be registered.
    */
    explicit uring_local_datagram_service(capy::execution_context& ctx)
        : base_service(ctx)
    {
    }

    // construct / destroy / shutdown / close / scheduler() are inherited
    // from uring_socket_service_base.

    /** Open an AF_UNIX datagram socket and associate it with an impl.

        Creates a non-blocking, close-on-exec socket via `socket(2)`.
        `family` is always `AF_UNIX` for local datagram sockets.

        @param impl     The socket implementation to initialise.
        @param family   Address family (`AF_UNIX`).
        @param type     Socket type (`SOCK_DGRAM`).
        @param protocol Protocol number (typically 0).
        @return Error code on failure, empty on success.
    */
    std::error_code open_socket(
        local_datagram_socket::implementation& impl,
        int family,
        int type,
        int protocol) override
    {
        auto& sock = static_cast<uring_local_datagram_socket&>(impl);
        int fd =
            ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
        if (fd < 0)
            return make_err(errno);
        // LCOV_EXCL_START: dead — open() guards is_open(), so open_socket
        // never runs against an already-open fd (assign_socket handles that).
        if (sock.fd_ >= 0)
            sock.close_socket();
        // LCOV_EXCL_STOP
        sock.fd_ = fd;
        sock.family_ = AF_UNIX;
        return {};
    }

    /** Adopt a pre-created fd into an impl (e.g. from `socketpair`).

        Takes ownership of `fd` on success; the caller retains ownership
        on failure.

        @param impl The socket implementation to assign to.
        @param fd   A valid, open, non-blocking AF_UNIX datagram fd.
        @return Error code on failure, empty on success.
    */
    std::error_code assign_socket(
        local_datagram_socket::implementation& impl,
        native_handle_type fd) override
    {
        auto& sock = static_cast<uring_local_datagram_socket&>(impl);
        int nfd    = static_cast<int>(fd);
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_socket_fd(nfd, SOCK_DGRAM, false))
            return ec;

        sock.fd_ = nfd;
        sock.family_ = AF_UNIX;

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            sock.set_local_endpoint(
                sockaddr_to_local_endpoint(local, local_len));
        else
            sock.set_local_endpoint(corosio::local_endpoint{});

        sockaddr_storage remote{};
        socklen_t remote_len = sizeof(remote);
        if (::getpeername(
                sock.fd_, reinterpret_cast<sockaddr*>(&remote), &remote_len) ==
            0)
            sock.remote_endpoint_ =
                sockaddr_to_local_endpoint(remote, remote_len);

        return {};
    }

    /** Bind the socket and capture the local endpoint via `getsockname`.

        @param impl The socket implementation to bind.
        @param ep   The local endpoint (path) to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code bind_socket(
        local_datagram_socket::implementation& impl,
        corosio::local_endpoint ep) override
    {
        auto& sock = static_cast<uring_local_datagram_socket&>(impl);
        sockaddr_storage addr{};
        socklen_t len = endpoint_to_sockaddr(ep, addr);
        if (::bind(sock.fd_, reinterpret_cast<sockaddr*>(&addr), len) < 0)
            return make_err(errno);

        sockaddr_storage local{};
        socklen_t local_len = sizeof(local);
        if (::getsockname(
                sock.fd_, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
            sock.set_local_endpoint(
                sockaddr_to_local_endpoint(local, local_len));
        else
            sock.set_local_endpoint(corosio::local_endpoint{});
        return {};
    }
};

inline void
uring_local_datagram_socket::retire() noexcept
{
    svc_->pool_.recycle(this);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_TYPES_HPP
