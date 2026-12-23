//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DATAGRAM_SOCKET_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DATAGRAM_SOCKET_HPP

#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/native/detail/reactor/reactor_basic_socket.hpp>
#include <boost/corosio/native/detail/reactor/reactor_descriptor_state.hpp>
#include <boost/corosio/native/detail/msg_flags.hpp>
#include <boost/corosio/native/detail/op_cache.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/buffers.hpp>

#include <coroutine>
#include <cstring>

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace boost::corosio::detail {

/** CRTP base for reactor-backed datagram socket implementations.

    Inherits shared data members and cancel/close/register logic
    from reactor_basic_socket. Adds datagram-specific I/O dispatch
    for both connectionless (send_to, recv_from) and connected
    (connect, send, recv) modes. Sends and receives of both modes
    share one record cache per direction, and any number of each may
    be in flight; they complete in the order they started.

    @tparam Derived    The concrete socket type (CRTP).
    @tparam Service    The backend's datagram service type.
    @tparam ConnOp     The backend's connect op type.
    @tparam SendOp     The backend's datagram send op type.
    @tparam RecvOp     The backend's datagram receive op type.
    @tparam WaitOp     The backend's wait op type.
    @tparam DescState  The backend's descriptor_state type.
    @tparam ImplBase   The public vtable base
                       (udp_socket::implementation or
                        local_datagram_socket::implementation).
    @tparam Endpoint   The endpoint type (endpoint or local_endpoint).
*/
template<
    class Derived,
    class Service,
    class ConnOp,
    class SendOp,
    class RecvOp,
    class WaitOp,
    class DescState,
    class ImplBase = udp_socket::implementation,
    class Endpoint = endpoint>
class reactor_datagram_socket
    : public reactor_basic_socket<
          Derived,
          ImplBase,
          Service,
          DescState,
          Endpoint>
{
    using base_type =
        reactor_basic_socket<Derived, ImplBase, Service, DescState, Endpoint>;
    using self_type = reactor_datagram_socket<
        Derived,
        Service,
        ConnOp,
        SendOp,
        RecvOp,
        WaitOp,
        DescState,
        ImplBase,
        Endpoint>;
    friend base_type;
    friend reactor_io_core<Derived, Service, DescState>;
    friend Derived;

protected:
    // NOLINTNEXTLINE(bugprone-crtp-constructor-accessibility)
    explicit reactor_datagram_socket(Service& svc) noexcept : base_type(svc) {}

protected:
    Endpoint remote_endpoint_;

public:
    /// Pending connect operation slot.
    ConnOp conn_;

    /// Records for send / send_to operations (guarded by the descriptor
    /// mutex).
    op_cache<SendOp> send_ops_;

    /// Records for recv / recv_from operations (guarded by the descriptor
    /// mutex).
    op_cache<RecvOp> recv_ops_;

    /// Pending wait-for-read operation slot.
    WaitOp wait_rd_;

    /// Pending wait-for-write operation slot.
    WaitOp wait_wr_;

    /// Pending wait-for-error operation slot.
    WaitOp wait_er_;

    ~reactor_datagram_socket() override = default;

    /// Return the cached remote endpoint.
    Endpoint remote_endpoint() const noexcept override
    {
        return remote_endpoint_;
    }

    /// Return a completed send's record to its cache.
    void release_op(SendOp& op) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(this->desc_state_.mutex);
        send_ops_.release(op);
    }

    /// Return a completed receive's record to its cache.
    void release_op(RecvOp& op) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(this->desc_state_.mutex);
        recv_ops_.release(op);
    }

    // --- Virtual method overrides (satisfy ImplBase pure virtuals) ---

    std::coroutine_handle<> send_to(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        Endpoint dest,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return do_send_to(
            std::move(cont), ex, buf, dest, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> recv_from(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param buf,
        Endpoint* source,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return do_recv_from(
            std::move(cont), ex, buf, source, flags, token, ec, bytes_out);
    }

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        Endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        return do_connect(std::move(cont), ex, ep, token, ec);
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
        return do_send(std::move(cont), ex, buf, flags, token, ec, bytes_out);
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
        return do_recv(std::move(cont), ex, buf, flags, token, ec, bytes_out);
    }

    void cancel() noexcept override
    {
        this->do_cancel();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        return do_wait(std::move(cont), ex, w, token, ec);
    }

    // --- End virtual overrides ---

    /// Close the socket (non-virtual, called by the service).
    void close_socket() noexcept
    {
        do_close_socket();
    }

    /// Cache authoritative local and remote endpoints.
    void set_endpoints(Endpoint local, Endpoint remote) noexcept
    {
        this->set_local_endpoint(std::move(local));
        remote_endpoint_ = std::move(remote);
    }

    /// Cache remote endpoint and mark local endpoint for lazy resolution.
    void
    set_endpoints_lazy_local(Endpoint fallback_local, Endpoint remote) noexcept
    {
        this->mark_local_endpoint_lazy(std::move(fallback_local));
        remote_endpoint_ = std::move(remote);
    }

    /// Return the current cached local endpoint value without querying the fd.
    Endpoint const& cached_local_endpoint() const noexcept
    {
        return this->local_endpoint_;
    }

    /** Shared send_to dispatch.

        Tries sendmsg() speculatively. On success or hard error,
        returns via inline budget or posts through queue.
        On EAGAIN, registers with the reactor.
    */
    std::coroutine_handle<> do_send_to(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        Endpoint const& dest,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return do_send_impl(
            std::move(cont), ex, param, &dest, flags, token, ec, bytes_out);
    }

    /** Shared recv_from dispatch.

        Tries recvmsg() speculatively. On success or hard error,
        returns via inline budget or posts through queue.
        On EAGAIN, registers with the reactor.
    */
    std::coroutine_handle<> do_recv_from(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        Endpoint* source,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return do_recv_impl(
            std::move(cont), ex, param, source, flags, token, ec, bytes_out);
    }

    /** Shared connect dispatch.

        Tries connect() speculatively. On synchronous completion,
        returns via inline budget or posts through queue.
        The result is always synchronous: a datagram connect only
        records the peer address in the kernel.
    */
    std::coroutine_handle<> do_connect(
        capy::coro_chain&&,
        capy::executor_ref,
        Endpoint const&,
        std::stop_token const&,
        std::error_code*);

    /** Shared connected send dispatch. */
    std::coroutine_handle<> do_send(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return do_send_impl(
            std::move(cont), ex, param, nullptr, flags, token, ec, bytes_out);
    }

    /** Shared connected recv dispatch. */
    std::coroutine_handle<> do_recv(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        return do_recv_impl(
            std::move(cont), ex, param, nullptr, flags, token, ec, bytes_out);
    }

    /** Shared readiness-wait dispatch. */
    std::coroutine_handle<> do_wait(
        capy::coro_chain&&,
        capy::executor_ref,
        wait_type,
        std::stop_token const&,
        std::error_code*);

    /** Close the socket and cancel pending operations.

        Extends the base do_close_socket() to also reset
        the remote endpoint.
    */
    void do_close_socket() noexcept
    {
        if (this->fd_ < 0)
            return;
        base_type::do_close_socket();
        remote_endpoint_ = Endpoint{};
    }

    native_handle_type do_release_socket() noexcept
    {
        auto fd          = base_type::do_release_socket();
        remote_endpoint_ = Endpoint{};
        return fd;
    }

    /** Reset op slots and the cached peer for recycling.

        @pre refs_ == 0, fd closed and deregistered, no op in flight.
    */
    void reuse() noexcept
    {
        base_type::reuse();
        remote_endpoint_ = Endpoint{};
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        auto quiet = []([[maybe_unused]] auto& op) {
            BOOST_COROSIO_ASSERT(!op.stop_cb);
        };
        send_ops_.for_each(quiet);
        recv_ops_.for_each(quiet);
        BOOST_COROSIO_ASSERT(send_ops_.idle());
        BOOST_COROSIO_ASSERT(recv_ops_.idle());
        BOOST_COROSIO_ASSERT(!wait_rd_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_wr_.stop_cb);
        BOOST_COROSIO_ASSERT(!wait_er_.stop_cb);
    }

#if !defined(NDEBUG)
    /// Extend base_type::poison() to the cached peer endpoint.
    void poison() noexcept
    {
        base_type::poison();
        std::memset(
            static_cast<void*>(&remote_endpoint_), 0xDB,
            sizeof(remote_endpoint_));
    }
#endif

    /** Shut down part or all of the full-duplex connection.

        Not an override — concrete backends forward here.

        @param what 0 = receive, 1 = send, 2 = both.
    */
    std::error_code do_shutdown(int what) noexcept
    {
        int how;
        switch (what)
        {
        case 0:
            how = SHUT_RD;
            break;
        case 1:
            how = SHUT_WR;
            break;
        case 2:
            how = SHUT_RDWR;
            break;
        default:
            return make_err(EINVAL);
        }
        if (::shutdown(this->fd_, how) != 0)
            return make_err(errno);
        return {};
    }

private:
    /* Describe `param` in `iov`, which holds max_buffers entries. An
       empty sequence becomes one entry of `empty_len` bytes over
       `empty`: BSD and macOS need an iovec even for an empty datagram. */
    static int to_iovecs(
        buffer_param const& param,
        iovec* iov,
        char* empty,
        std::size_t empty_len) noexcept
    {
        constexpr std::size_t max = SendOp::max_buffers;
        static_assert(max == RecvOp::max_buffers);
        capy::mutable_buffer bufs[max];
        auto const count = param.copy_to(bufs, max);
        for (std::size_t i = 0; i < count; ++i)
        {
            iov[i].iov_base = bufs[i].data();
            iov[i].iov_len  = bufs[i].size();
        }
        if (count != 0)
            return static_cast<int>(count);
        iov[0].iov_base = empty;
        iov[0].iov_len  = empty_len;
        return 1;
    }

    /// Take a record from @a c.
    template<class Op>
    Op& acquire_op(op_cache<Op>& c) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lock(this->desc_state_.mutex);
        return c.acquire();
    }

    /* Hand a finished result to the caller through a record, for a
       spent inline budget. `prepare` adds what the completion needs
       beyond the result. */
    template<class Op, class Prepare>
    std::coroutine_handle<> post_result(
        op_cache<Op>& c,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out,
        int err,
        std::size_t bytes,
        Prepare prepare) noexcept
    {
        auto& op = acquire_op(c);
        op.reset();
        prepare(op);
        arm(op, std::move(cont), ex, token, ec, bytes_out);
        op.complete(err, bytes);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    /// Give @a op the caller to resume and where its result goes.
    template<class Op>
    void
    arm(Op& op,
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
    {
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
    }

    std::coroutine_handle<> do_send_impl(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        Endpoint const* dest,
        int flags,
        std::stop_token const&,
        std::error_code*,
        std::size_t*);

    std::coroutine_handle<> do_recv_impl(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        Endpoint* source,
        int flags,
        std::stop_token const&,
        std::error_code*,
        std::size_t*);

    // CRTP callbacks for reactor_io_core cancel/close

    template<class Fn>
    void for_each_op(Fn fn) noexcept
    {
        fn(conn_);
        recv_ops_.for_each(fn);
        send_ops_.for_each(fn);
        fn(wait_rd_);
        fn(wait_wr_);
        fn(wait_er_);
    }

};

template<
    class Derived,
    class Service,
    class ConnOp,
    class SendOp,
    class RecvOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_datagram_socket<
    Derived,
    Service,
    ConnOp,
    SendOp,
    RecvOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_send_impl(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        Endpoint const* dest,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
{
    int const native_flags = to_native_msg_flags(flags);
#ifdef MSG_NOSIGNAL
    int const send_flags = native_flags | MSG_NOSIGNAL;
#else
    int const send_flags = native_flags;
#endif

    sockaddr_storage dest_storage{};
    socklen_t const dest_len = dest
        ? to_sockaddr(*dest, this->native_family(), dest_storage)
        : socklen_t(0);

    auto& q = this->desc_state_.write_ops;
    // With sends parked, trying this one now would overtake them.
    bool const behind = q.maybe_nonempty();

    if (!behind)
    {
        char empty_byte = 0;
        iovec iov[SendOp::max_buffers];
        int const count = to_iovecs(param, iov, &empty_byte, 0);
        msghdr msg{};
        if (dest_len > 0)
        {
            msg.msg_name    = &dest_storage;
            msg.msg_namelen = dest_len;
        }
        msg.msg_iov    = iov;
        msg.msg_iovlen = static_cast<std::size_t>(count);

        ssize_t n;
        do
        {
            n = ::sendmsg(this->fd_, &msg, send_flags);
        }
        while (n < 0 && errno == EINTR);

        if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
        {
            int err    = (n < 0) ? errno : 0;
            auto bytes = (n > 0) ? static_cast<std::size_t>(n) : std::size_t(0);

            if (this->svc_.scheduler().try_consume_inline_budget())
            {
                *ec        = err ? make_err(err) : std::error_code{};
                *bytes_out = bytes;
                return dispatch_coro(ex, std::move(cont));
            }
            return post_result(
                send_ops_, std::move(cont), ex, token, ec, bytes_out, err,
                bytes, [](SendOp&) noexcept {});
        }
    }

    auto& op = acquire_op(send_ops_);
    op.reset();
    op.iovec_count = to_iovecs(param, op.iovecs, &op.empty_buf, 0);
    if (dest_len > 0)
    {
        op.dest_storage = dest_storage;
        op.dest_len     = dest_len;
    }
    op.fd        = this->fd_;
    op.msg_flags = native_flags;
    arm(op, std::move(cont), ex, token, ec, bytes_out);

    if (behind)
        this->start_behind(op, q, this->desc_state_.write_ready, true);
    else
        this->register_op(op, q, this->desc_state_.write_ready, true);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class SendOp,
    class RecvOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_datagram_socket<
    Derived,
    Service,
    ConnOp,
    SendOp,
    RecvOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_recv_impl(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        Endpoint* source,
        int flags,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
{
    int const native_flags = to_native_msg_flags(flags);

    auto& q = this->desc_state_.read_ops;
    // With receives parked, trying this one now would overtake them.
    bool const behind = q.maybe_nonempty();

    if (!behind)
    {
        // An empty buffer still takes one byte, so the datagram is
        // consumed; its size is reported as zero.
        char empty_byte = 0;
        iovec iov[RecvOp::max_buffers];
        int const count  = to_iovecs(param, iov, &empty_byte, 1);
        bool const empty = iov[0].iov_base == &empty_byte;
        sockaddr_storage src_storage{};
        msghdr msg{};
        if (source)
        {
            msg.msg_name    = &src_storage;
            msg.msg_namelen = sizeof(src_storage);
        }
        msg.msg_iov    = iov;
        msg.msg_iovlen = static_cast<std::size_t>(count);

        ssize_t n;
        do
        {
            n = ::recvmsg(this->fd_, &msg, native_flags);
        }
        while (n < 0 && errno == EINTR);

        if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
        {
            int err    = (n < 0) ? errno : 0;
            auto bytes = (n > 0 && !empty) ? static_cast<std::size_t>(n)
                                           : std::size_t(0);

            if (this->svc_.scheduler().try_consume_inline_budget())
            {
                *ec        = err ? make_err(err) : std::error_code{};
                *bytes_out = bytes;
                if (source && !err)
                    *source = from_sockaddr_as(
                        src_storage, msg.msg_namelen, Endpoint{});
                return dispatch_coro(ex, std::move(cont));
            }
            // The completion writes the source, as it does for a parked
            // receive, so a stop landing meanwhile is decided the same way.
            return post_result(
                recv_ops_, std::move(cont), ex, token, ec, bytes_out, err,
                bytes, [&](RecvOp& op) noexcept {
                    if (source && !err)
                    {
                        op.source_out     = source;
                        op.source_storage = src_storage;
                        op.source_addrlen = msg.msg_namelen;
                    }
                });
        }
    }

    auto& op = acquire_op(recv_ops_);
    op.reset();
    op.iovec_count  = to_iovecs(param, op.iovecs, &op.empty_buf, 1);
    op.empty_buffer = op.iovecs[0].iov_base == &op.empty_buf;
    op.fd           = this->fd_;
    op.source_out   = source;
    op.msg_flags    = native_flags;
    arm(op, std::move(cont), ex, token, ec, bytes_out);

    if (behind)
        this->start_behind(op, q, this->desc_state_.read_ready);
    else
        this->register_op(op, q, this->desc_state_.read_ready);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class SendOp,
    class RecvOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_datagram_socket<
    Derived,
    Service,
    ConnOp,
    SendOp,
    RecvOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        Endpoint const& ep,
        std::stop_token const& token,
        std::error_code* ec)
{
    auto& op = conn_;

    sockaddr_storage storage{};
    socklen_t addrlen = to_sockaddr(ep, this->native_family(), storage);
    int result =
        ::connect(this->fd_, reinterpret_cast<sockaddr*>(&storage), addrlen);

    if (result == 0)
        set_endpoints_lazy_local(this->local_endpoint_, ep);

    // A datagram connect cannot block — it only records the peer
    // address — so the result is handled synchronously; the deferred
    // arm exists for a spent inline budget, not for a parked op.
    int err = (result < 0) ? errno : 0;
    if (this->svc_.scheduler().try_consume_inline_budget())
    {
        *ec = err ? make_err(err) : std::error_code{};
        return dispatch_coro(ex, std::move(cont));
    }
    op.reset();
    op.cont            = std::move(cont);
    op.ex              = ex;
    op.ec_out          = ec;
    op.fd              = this->fd_;
    op.target_endpoint = ep;
    op.start(token, static_cast<Derived*>(this));
    op.object_ref_ = detail::object_ref(this);
    op.complete(err, 0);
    this->svc_.post(&op);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class SendOp,
    class RecvOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_datagram_socket<
    Derived,
    Service,
    ConnOp,
    SendOp,
    RecvOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token const& token,
        std::error_code* ec)
{
    WaitOp* op_ptr;
    reactor_op_base** desc_slot_ptr;
    std::uint32_t event;

    if (w == wait_type::read)
    {
        op_ptr        = &wait_rd_;
        desc_slot_ptr = &this->desc_state_.wait_read_op;
        event         = reactor_event_read;
    }
    else if (w == wait_type::write)
    {
        op_ptr        = &wait_wr_;
        desc_slot_ptr = &this->desc_state_.wait_write_op;
        event         = reactor_event_write;
    }
    else // wait_type::error
    {
        op_ptr        = &wait_er_;
        desc_slot_ptr = &this->desc_state_.wait_error_op;
        event         = reactor_event_error;
    }

    auto& op = *op_ptr;

    int perr = 0;
    if (WaitOp::probe(this->fd_, event, perr))
    {
        if (this->svc_.scheduler().try_consume_inline_budget())
        {
            *ec = perr ? make_err(perr) : std::error_code{};
            return dispatch_coro(ex, std::move(cont));
        }
        op.reset();
        op.wait_event = event;
        op.cont       = std::move(cont);
        op.ex         = ex;
        op.ec_out     = ec;
        op.fd         = this->fd_;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(perr, 0);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    op.reset();
    op.wait_event = event;
    op.cont       = std::move(cont);
    op.ex         = ex;
    op.ec_out     = ec;
    op.fd         = this->fd_;
    op.start(token, static_cast<Derived*>(this));
    op.object_ref_ = detail::object_ref(this);

    bool force_probe = true;
    this->register_op(
        op, *desc_slot_ptr, force_probe, event == reactor_event_write);
    return std::noop_coroutine();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_DATAGRAM_SOCKET_HPP
