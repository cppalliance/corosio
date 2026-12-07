//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_STREAM_SOCKET_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_STREAM_SOCKET_HPP

#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/native/detail/reactor/reactor_basic_socket.hpp>
#include <boost/corosio/native/detail/reactor/reactor_descriptor_state.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/buffers.hpp>

#include <coroutine>
#include <cstring>

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace boost::corosio::detail {

/** CRTP base for reactor-backed stream socket implementations.

    Inherits shared data members and cancel/close/register logic
    from reactor_basic_socket. Adds the stream-specific remote
    endpoint, shutdown, and I/O dispatch (connect, read, write, wait).

    @tparam Derived   The concrete socket type (CRTP).
    @tparam Service   The backend's socket service type.
    @tparam ConnOp    The backend's connect op type.
    @tparam ReadOp    The backend's read op type.
    @tparam WriteOp   The backend's write op type.
    @tparam WaitOp    The backend's wait op type.
    @tparam DescState The backend's descriptor_state type.
    @tparam ImplBase  The public vtable base
                      (tcp_socket::implementation or
                       local_stream_socket::implementation).
    @tparam Endpoint  The endpoint type (endpoint or local_endpoint).
*/
template<
    class Derived,
    class Service,
    class ConnOp,
    class ReadOp,
    class WriteOp,
    class WaitOp,
    class DescState,
    class ImplBase = tcp_socket::implementation,
    class Endpoint = endpoint>
class reactor_stream_socket
    : public reactor_basic_socket<
          Derived,
          ImplBase,
          Service,
          DescState,
          Endpoint>
{
    using base_type =
        reactor_basic_socket<Derived, ImplBase, Service, DescState, Endpoint>;
    using self_type = reactor_stream_socket<
        Derived,
        Service,
        ConnOp,
        ReadOp,
        WriteOp,
        WaitOp,
        DescState,
        ImplBase,
        Endpoint>;
    friend base_type;
    friend reactor_io_core<Derived, Service, DescState>;
    friend Derived;

protected:
    // NOLINTNEXTLINE(bugprone-crtp-constructor-accessibility)
    explicit reactor_stream_socket(Service& svc) noexcept : base_type(svc) {}

protected:
    Endpoint remote_endpoint_;

public:
    /// Pending connect operation slot.
    ConnOp conn_;

    /// Pending read operation slot.
    ReadOp rd_;

    /// Pending write operation slot.
    WriteOp wr_;

    /// Pending wait-for-read operation slot.
    WaitOp wait_rd_;

    /// Pending wait-for-write operation slot.
    WaitOp wait_wr_;

    /// Pending wait-for-error operation slot.
    WaitOp wait_er_;

    ~reactor_stream_socket() override = default;

    /// Return the cached remote endpoint.
    Endpoint remote_endpoint() const noexcept override
    {
        return remote_endpoint_;
    }

    // --- Virtual method overrides (satisfy ImplBase pure virtuals) ---

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        Endpoint ep,
        std::stop_token token,
        std::error_code* ec) override
    {
        return do_connect(std::move(cont), ex, ep, token, ec);
    }

    std::coroutine_handle<> read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return do_read_some(
            std::move(cont), ex, param, token, ec, bytes_out);
    }

    std::coroutine_handle<> write_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes_out) override
    {
        return do_write_some(
            std::move(cont), ex, param, token, ec, bytes_out);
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

    std::error_code shutdown(corosio::shutdown_type what) noexcept override
    {
        return do_shutdown(static_cast<int>(what));
    }

    void cancel() noexcept override
    {
        this->do_cancel();
    }

    // --- End virtual overrides ---

    /// Close the socket (non-virtual, called by the service).
    void close_socket() noexcept
    {
        this->do_close_socket();
    }

    /** Shut down part or all of the full-duplex connection.

        @param what 0 = receive, 1 = send, 2 = both.
    */
    std::error_code do_shutdown(int what) noexcept
    {
        int how;
        switch (what)
        {
        case 0: // shutdown_receive
            how = SHUT_RD;
            break;
        case 1: // shutdown_send
            how = SHUT_WR;
            break;
        case 2: // shutdown_both
            how = SHUT_RDWR;
            break;
        default:
            return make_err(EINVAL);
        }
        if (::shutdown(this->fd_, how) != 0)
            return make_err(errno);
        return {};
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

    /** Shared connect dispatch.

        Tries the connect syscall speculatively. On synchronous
        completion, returns via inline budget or posts through queue.
        On EINPROGRESS, registers with the reactor.
    */
    std::coroutine_handle<> do_connect(
        capy::coro_chain&&,
        capy::executor_ref,
        Endpoint const&,
        std::stop_token const&,
        std::error_code*);

    /** Shared scatter-read dispatch.

        Tries readv() speculatively. On success or hard error,
        returns via inline budget or posts through queue.
        On EAGAIN, registers with the reactor.
    */
    std::coroutine_handle<> do_read_some(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        std::stop_token const&,
        std::error_code*,
        std::size_t*);

    /** Shared gather-write dispatch.

        Tries the write via WriteOp::write_policy speculatively.
        On success or hard error, returns via inline budget or
        posts through queue. On EAGAIN, registers with the reactor.
    */
    std::coroutine_handle<> do_write_some(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        std::stop_token const&,
        std::error_code*,
        std::size_t*);

    /** Shared readiness-wait dispatch.

        Every wait type probes the descriptor with a zero-timeout
        `poll()` and completes at once if the condition already
        holds; otherwise the op re-probes under the descriptor mutex
        and parks, completing when a reactor event arrives and a
        fresh probe confirms the condition. A write wait therefore
        completes only while a non-blocking write can make progress.
    */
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

    /// Release ownership of the descriptor and drop the cached peer.
    native_handle_type do_release_socket() noexcept
    {
        auto fd          = base_type::do_release_socket();
        remote_endpoint_ = Endpoint{};
        return fd;
    }

    /** Reset op slots and the cached peer for recycling.

        Each op's own `reset()` runs again at its next `do_*` call
        before any field is read, so only `remote_endpoint_` needs an
        active reset here; `stop_cb` is checked instead of reset — a
        still-armed callback would mean a stop_token outlived the op's
        completion, which `reset()` always disengages, so asserting it
        is what actually catches a missed completion rather than
        papering over it.

        @pre refs_ == 0, fd closed and deregistered, no op in flight.
    */
    void reuse() noexcept
    {
        base_type::reuse();
        remote_endpoint_ = Endpoint{};
        BOOST_COROSIO_ASSERT(!conn_.stop_cb);
        BOOST_COROSIO_ASSERT(!rd_.stop_cb);
        BOOST_COROSIO_ASSERT(!wr_.stop_cb);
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

private:
    // CRTP callbacks for reactor_io_core cancel/close

    template<class Op>
    reactor_op_base** op_to_desc_slot(Op& op) noexcept
    {
        if (&op == static_cast<void*>(&conn_))
            return &this->desc_state_.connect_op;
        if (&op == static_cast<void*>(&rd_))
            return &this->desc_state_.read_op;
        if (&op == static_cast<void*>(&wr_))
            return &this->desc_state_.write_op;
        if (&op == static_cast<void*>(&wait_rd_))
            return &this->desc_state_.wait_read_op;
        if (&op == static_cast<void*>(&wait_wr_))
            return &this->desc_state_.wait_write_op;
        if (&op == static_cast<void*>(&wait_er_))
            return &this->desc_state_.wait_error_op;
        return nullptr;
    }

    template<class Fn>
    void for_each_op(Fn fn) noexcept
    {
        fn(conn_);
        fn(rd_);
        fn(wr_);
        fn(wait_rd_);
        fn(wait_wr_);
        fn(wait_er_);
    }

    template<class Fn>
    void for_each_desc_entry(Fn fn) noexcept
    {
        fn(conn_, this->desc_state_.connect_op);
        fn(rd_, this->desc_state_.read_op);
        fn(wr_, this->desc_state_.write_op);
        fn(wait_rd_, this->desc_state_.wait_read_op);
        fn(wait_wr_, this->desc_state_.wait_write_op);
        fn(wait_er_, this->desc_state_.wait_error_op);
    }
};

template<
    class Derived,
    class Service,
    class ConnOp,
    class ReadOp,
    class WriteOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_stream_socket<
    Derived,
    Service,
    ConnOp,
    ReadOp,
    WriteOp,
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

    if (result == 0 || (errno != EINPROGRESS && errno != EINTR))
    {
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

    // EINPROGRESS — register with reactor
    op.reset();
    op.cont            = std::move(cont);
    op.ex              = ex;
    op.ec_out          = ec;
    op.fd              = this->fd_;
    op.target_endpoint = ep;
    op.start(token, static_cast<Derived*>(this));
    op.object_ref_ = detail::object_ref(this);

    this->register_op(
        op, this->desc_state_.connect_op, this->desc_state_.write_ready, true);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class ReadOp,
    class WriteOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_stream_socket<
    Derived,
    Service,
    ConnOp,
    ReadOp,
    WriteOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
{
    // Closed-object contract: complete with bad_file_descriptor without
    // touching the kernel or the unregistered descriptor state.
    if (this->fd_ < 0)
    {
        auto& op = rd_;
        op.reset();
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(EBADF, 0);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    capy::mutable_buffer single;
    if (param.try_single(single))
    {
        if (single.size() == 0)
        {
            auto& op = rd_;
            op.reset();
            op.empty_buffer_read = true;
            op.cont              = std::move(cont);
            op.ex                = ex;
            op.ec_out            = ec;
            op.bytes_out         = bytes_out;
            op.start(token, static_cast<Derived*>(this));
            op.object_ref_ = detail::object_ref(this);
            op.complete(0, 0);
            this->svc_.post(&op);
            return std::noop_coroutine();
        }

        ssize_t n;
        do
        {
            n = ::recv(this->fd_, single.data(), single.size(), 0);
        }
        while (n < 0 && errno == EINTR);

        if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
        {
            int err    = (n < 0) ? errno : 0;
            auto bytes = (n > 0) ? static_cast<std::size_t>(n) : std::size_t(0);

            if (this->svc_.scheduler().try_consume_inline_budget())
            {
                if (err)
                    *ec = make_err(err);
                else if (n == 0)
                    *ec = capy::error::eof;
                else
                    *ec = {};
                *bytes_out = bytes;
                return dispatch_coro(ex, std::move(cont));
            }
            auto& op = rd_;
            op.reset();
            op.cont      = std::move(cont);
            op.ex        = ex;
            op.ec_out    = ec;
            op.bytes_out = bytes_out;
            op.start(token, static_cast<Derived*>(this));
            op.object_ref_ = detail::object_ref(this);
            op.complete(err, bytes);
            this->svc_.post(&op);
            return std::noop_coroutine();
        }

        auto& op = rd_;
        op.reset();
        op.iovecs[0].iov_base = single.data();
        op.iovecs[0].iov_len  = single.size();
        op.iovec_count        = 1;
        op.cont               = std::move(cont);
        op.ex                 = ex;
        op.ec_out             = ec;
        op.bytes_out          = bytes_out;
        op.fd                 = this->fd_;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);

        this->register_op(
            op, this->desc_state_.read_op, this->desc_state_.read_ready);
        return std::noop_coroutine();
    }

    auto& op = rd_;
    op.reset();

    capy::mutable_buffer bufs[ReadOp::max_buffers];
    op.iovec_count = static_cast<int>(param.copy_to(bufs, ReadOp::max_buffers));

    if (op.iovec_count == 0 || (op.iovec_count == 1 && bufs[0].size() == 0))
    {
        op.empty_buffer_read = true;
        op.cont              = std::move(cont);
        op.ex                = ex;
        op.ec_out            = ec;
        op.bytes_out         = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(0, 0);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    for (int i = 0; i < op.iovec_count; ++i)
    {
        op.iovecs[i].iov_base = bufs[i].data();
        op.iovecs[i].iov_len  = bufs[i].size();
    }

    // Speculative read; for the single-buffer case use recv() so the
    // kernel skips the readv iov_iter setup.
    ssize_t n;
    if (op.iovec_count == 1)
    {
        do
        {
            n = ::recv(this->fd_, bufs[0].data(), bufs[0].size(), 0);
        }
        while (n < 0 && errno == EINTR);
    }
    else
    {
        do
        {
            n = ::readv(this->fd_, op.iovecs, op.iovec_count);
        }
        while (n < 0 && errno == EINTR);
    }

    if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
    {
        int err    = (n < 0) ? errno : 0;
        auto bytes = (n > 0) ? static_cast<std::size_t>(n) : std::size_t(0);

        if (this->svc_.scheduler().try_consume_inline_budget())
        {
            if (err)
                *ec = make_err(err);
            else if (n == 0)
                *ec = capy::error::eof;
            else
                *ec = {};
            *bytes_out = bytes;
            return dispatch_coro(ex, std::move(cont));
        }
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(err, bytes);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    // EAGAIN — register with reactor
    op.cont      = std::move(cont);
    op.ex        = ex;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.fd        = this->fd_;
    op.start(token, static_cast<Derived*>(this));
    op.object_ref_ = detail::object_ref(this);

    this->register_op(
        op, this->desc_state_.read_op, this->desc_state_.read_ready);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class ReadOp,
    class WriteOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_stream_socket<
    Derived,
    Service,
    ConnOp,
    ReadOp,
    WriteOp,
    WaitOp,
    DescState,
    ImplBase,
    Endpoint>::
    do_write_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        buffer_param param,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes_out)
{
    // Closed-object contract: complete with bad_file_descriptor without
    // touching the kernel or the unregistered descriptor state.
    if (this->fd_ < 0)
    {
        auto& op = wr_;
        op.reset();
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(EBADF, 0);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    capy::mutable_buffer single;
    if (param.try_single(single))
    {
        if (single.size() == 0)
        {
            auto& op = wr_;
            op.reset();
            op.cont      = std::move(cont);
            op.ex        = ex;
            op.ec_out    = ec;
            op.bytes_out = bytes_out;
            op.start(token, static_cast<Derived*>(this));
            op.object_ref_ = detail::object_ref(this);
            op.complete(0, 0);
            this->svc_.post(&op);
            return std::noop_coroutine();
        }

        ssize_t n = WriteOp::write_policy::write_one(
            this->fd_, single.data(), single.size());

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
            auto& op = wr_;
            op.reset();
            op.cont      = std::move(cont);
            op.ex        = ex;
            op.ec_out    = ec;
            op.bytes_out = bytes_out;
            op.start(token, static_cast<Derived*>(this));
            op.object_ref_ = detail::object_ref(this);
            op.complete(err, bytes);
            this->svc_.post(&op);
            return std::noop_coroutine();
        }

        auto& op = wr_;
        op.reset();
        op.iovecs[0].iov_base = single.data();
        op.iovecs[0].iov_len  = single.size();
        op.iovec_count        = 1;
        op.cont               = std::move(cont);
        op.ex                 = ex;
        op.ec_out             = ec;
        op.bytes_out          = bytes_out;
        op.fd                 = this->fd_;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);

        this->register_op(
            op, this->desc_state_.write_op, this->desc_state_.write_ready,
            true);
        return std::noop_coroutine();
    }

    auto& op = wr_;
    op.reset();

    capy::mutable_buffer bufs[WriteOp::max_buffers];
    op.iovec_count =
        static_cast<int>(param.copy_to(bufs, WriteOp::max_buffers));

    if (op.iovec_count == 0 || (op.iovec_count == 1 && bufs[0].size() == 0))
    {
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(0, 0);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    for (int i = 0; i < op.iovec_count; ++i)
    {
        op.iovecs[i].iov_base = bufs[i].data();
        op.iovecs[i].iov_len  = bufs[i].size();
    }

    // Speculative write; the single-buffer case dispatches to a
    // backend-specific fast path so the kernel skips msghdr/iov_iter
    // setup (and so each backend can pick the right SIGPIPE strategy).
    ssize_t n;
    if (op.iovec_count == 1)
    {
        n = WriteOp::write_policy::write_one(
            this->fd_, bufs[0].data(), bufs[0].size());
    }
    else
    {
        n = WriteOp::write_policy::write(this->fd_, op.iovecs, op.iovec_count);
    }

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
        op.cont      = std::move(cont);
        op.ex        = ex;
        op.ec_out    = ec;
        op.bytes_out = bytes_out;
        op.start(token, static_cast<Derived*>(this));
        op.object_ref_ = detail::object_ref(this);
        op.complete(err, bytes);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    // EAGAIN — register with reactor
    op.cont      = std::move(cont);
    op.ex        = ex;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.fd        = this->fd_;
    op.start(token, static_cast<Derived*>(this));
    op.object_ref_ = detail::object_ref(this);

    this->register_op(
        op, this->desc_state_.write_op, this->desc_state_.write_ready, true);
    return std::noop_coroutine();
}

template<
    class Derived,
    class Service,
    class ConnOp,
    class ReadOp,
    class WriteOp,
    class WaitOp,
    class DescState,
    class ImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_stream_socket<
    Derived,
    Service,
    ConnOp,
    ReadOp,
    WriteOp,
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
    // Pick refs up-front to avoid duplicating the register_op call.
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

    // Speculative probe, mirroring the speculative read: an
    // edge-triggered reactor cannot report a condition that already
    // holds, so a wait initiated on an already-ready socket would
    // otherwise park forever.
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

    // Force register_op's ready path so the wait op re-probes under
    // the descriptor mutex before parking. An edge consumed between
    // the speculative probe above and the park (a concurrent short
    // read, or an error event dispatched to an empty slot) would
    // otherwise leave the wait parked on a ready socket.
    bool force_probe = true;
    this->register_op(
        op, *desc_slot_ptr, force_probe, event == reactor_event_write);
    return std::noop_coroutine();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_STREAM_SOCKET_HPP
