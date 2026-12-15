//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_LOCAL_STREAM_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_LOCAL_STREAM_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/local_stream_service.hpp>

#include <boost/corosio/native/detail/iocp/win_dissociate.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/corosio/native/detail/iocp/win_local_stream_acceptor.hpp>
#include <boost/corosio/native/detail/iocp/win_local_stream_socket.hpp>
#include <boost/corosio/native/detail/iocp/win_tcp_acceptor_service.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_wsa_init.hpp>

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>

#include <ws2tcpip.h>

namespace boost::corosio::detail {

/* IOCP local stream socket service.

   Inherits from local_stream_service to enable runtime polymorphism
   via use_service<local_stream_service>(). Reuses the ConnectEx /
   AcceptEx function pointers already loaded by win_tcp_service.
*/
class BOOST_COROSIO_DECL win_local_stream_service final
    : private win_wsa_init
    , public local_stream_service
{
    friend class win_local_stream_socket;
    friend class win_local_stream_acceptor;

public:
    inline io_object::implementation* construct() override;

    inline void destroy(io_object::implementation* p) override;

    inline void close(io_object::handle& h) override;

    inline explicit win_local_stream_service(capy::execution_context& ctx);

    win_local_stream_service(win_local_stream_service const&) = delete;
    win_local_stream_service&
    operator=(win_local_stream_service const&) = delete;

    inline void shutdown() override;

    inline std::error_code open_socket(
        local_stream_socket::implementation& impl,
        int family,
        int type,
        int protocol) override;

    inline std::error_code assign_socket(
        local_stream_socket::implementation& impl,
        native_handle_type fd) override;

    inline std::error_code open_socket_internal(
        win_local_stream_socket& impl, int family, int type, int protocol);

    inline win_local_stream_acceptor* acquire_acceptor_impl();

    inline std::error_code open_acceptor_socket(
        win_local_stream_acceptor& impl, int family, int type, int protocol);

    inline std::error_code assign_acceptor_socket(
        win_local_stream_acceptor& impl, native_handle_type fd);

    inline std::error_code
    bind_acceptor(win_local_stream_acceptor& impl, corosio::local_endpoint ep);

    inline std::error_code
    listen_acceptor(win_local_stream_acceptor& impl, int backlog);

    inline void* native_handle() const noexcept;
    inline LPFN_CONNECTEX connect_ex() const noexcept;
    inline LPFN_ACCEPTEX accept_ex() const noexcept;

    inline void post(overlapped_op* op);
    inline void on_pending(overlapped_op* op) noexcept;
    inline void
    on_completion(overlapped_op* op, DWORD error, DWORD bytes) noexcept;
    inline void work_started() noexcept;
    inline void work_finished() noexcept;

    /** Return the owning IOCP scheduler. */
    win_scheduler& scheduler() noexcept
    {
        return sched_;
    }

private:
    win_tcp_service& tcp_svc_;
    win_scheduler& sched_;
    void* iocp_;
    BOOST_COROSIO_MSVC_WARNING_PUSH
    BOOST_COROSIO_MSVC_WARNING_DISABLE(4251) // detail:: members, dll-interface
    object_pool<win_local_stream_socket> pool_;
    object_pool<win_local_stream_acceptor> acceptor_pool_;
    BOOST_COROSIO_MSVC_WARNING_POP
};

// ============================================================
// Operation constructors
// ============================================================

inline local_stream_connect_op::local_stream_connect_op(
    win_local_stream_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline local_stream_read_op::local_stream_read_op(
    win_local_stream_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline local_stream_write_op::local_stream_write_op(
    win_local_stream_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline local_stream_wait_op::local_stream_wait_op(
    win_local_stream_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

// ============================================================
// Cancellation functions
// ============================================================

inline void
local_stream_connect_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<local_stream_connect_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
local_stream_read_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<local_stream_read_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
local_stream_write_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<local_stream_write_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
local_stream_wait_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<local_stream_wait_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    {
        std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
        if (op->internal.socket_ != INVALID_SOCKET)
        {
            ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
        }
    }
    op->internal.svc_.scheduler().cancel_wait(op);
}

// ============================================================
// connect_op completion handler
// ============================================================

inline void
local_stream_connect_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<local_stream_connect_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    op->stop_cb.reset();

    bool const is_cancelled = op->cancelled.load(std::memory_order_acquire);
    bool const success      = (op->dwError == 0 && !is_cancelled);
    if (success)
    {
        std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
        if (op->internal.socket_ != INVALID_SOCKET)
        {
            // Required after ConnectEx
            ::setsockopt(
                op->internal.socket_, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT,
                nullptr, 0);

            corosio::local_endpoint local_ep;
            sockaddr_storage local_storage{};
            int local_len = sizeof(local_storage);
            if (::getsockname(
                    op->internal.socket_,
                    reinterpret_cast<sockaddr*>(&local_storage),
                    &local_len) == 0)
                local_ep = from_sockaddr_local(
                    local_storage, static_cast<socklen_t>(local_len));
            op->internal.local_endpoint_  = local_ep;
            op->internal.remote_endpoint_ = op->target_endpoint;
        }
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler(is_cancelled);
}

// ============================================================
// read_op completion handler
// ============================================================

inline void
local_stream_read_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<local_stream_read_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

// ============================================================
// write_op completion handler
// ============================================================

inline void
local_stream_write_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<local_stream_write_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

// ============================================================
// wait_op completion handler
// ============================================================

inline void
local_stream_wait_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<local_stream_wait_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    // Only the zero-byte WSARecv read wait; write and error waits come
    // from the poll reactor through this op too.
    if (op->w == wait_type::read)
        op->dwError = normalize_read_wait_error(op->dwError);

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

// ============================================================
// win_local_stream_socket
// ============================================================

inline win_local_stream_socket::win_local_stream_socket(
    win_local_stream_service& svc) noexcept
    : svc_(svc)
    , conn_(*this)
    , rd_(*this)
    , wr_(*this)
    , wt_(*this)
{
    socket_mutex_.set_enabled(svc_.scheduler().io_locking_enabled());
}

inline void
win_local_stream_socket::reuse() noexcept
{
    BOOST_COROSIO_ASSERT(socket_ == INVALID_SOCKET);
    BOOST_COROSIO_ASSERT(!bound_);
    // A connect completing on another thread while the socket closed
    // can still have written these.
    local_endpoint_  = corosio::local_endpoint{};
    remote_endpoint_ = corosio::local_endpoint{};
    BOOST_COROSIO_ASSERT(!conn_.stop_cb);
    BOOST_COROSIO_ASSERT(!rd_.stop_cb);
    BOOST_COROSIO_ASSERT(!wr_.stop_cb);
    BOOST_COROSIO_ASSERT(!wt_.stop_cb);
}

inline void
win_local_stream_socket::set_socket(SOCKET s) noexcept
{
    socket_ = s;
    bound_  = (s != INVALID_SOCKET);
}

inline void
win_local_stream_socket::set_endpoints(
    corosio::local_endpoint local, corosio::local_endpoint remote) noexcept
{
    local_endpoint_  = local;
    remote_endpoint_ = remote;
}

inline std::coroutine_handle<>
win_local_stream_socket::connect(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    corosio::local_endpoint ep,
    std::stop_token token,
    std::error_code* ec)
{
    conn_.object_ref_ = detail::object_ref(this);

    auto& op = conn_;
    op.reset();
    op.cont            = std::move(cont);
    op.ex              = d;
    op.ec_out          = ec;
    op.target_endpoint = ep;
    op.start(token);

    svc_.work_started();

    // ConnectEx requires the socket to be bound. For AF_UNIX,
    // bind to a family-only sockaddr_un (empty path).
    if (!bound_)
    {
        un_sa_t bind_sa{};
        bind_sa.sun_family = AF_UNIX;
        socklen_t bind_len =
            static_cast<socklen_t>(offsetof(un_sa_t, sun_path));

        if (::bind(socket_, reinterpret_cast<sockaddr*>(&bind_sa), bind_len) ==
            SOCKET_ERROR)
        {
            svc_.on_completion(&op, ::WSAGetLastError(), 0);
            return std::noop_coroutine();
        }
        bound_ = true;
    }

    auto connect_ex = svc_.connect_ex();
    if (!connect_ex)
    {
        svc_.on_completion(&op, WSAEOPNOTSUPP, 0);
        return std::noop_coroutine();
    }

    sockaddr_storage storage{};
    socklen_t addrlen = detail::to_sockaddr(ep, storage);

    BOOL result = connect_ex(
        socket_, reinterpret_cast<sockaddr*>(&storage),
        static_cast<int>(addrlen), nullptr, 0, nullptr, &op);

    if (!result)
    {
        DWORD err = ::WSAGetLastError();
        if (err != ERROR_IO_PENDING)
        {
            svc_.on_completion(&op, err, 0);
            return std::noop_coroutine();
        }
    }

    // Must precede on_pending: once it runs another thread may
    // complete the op and recycle this impl.
    if (op.cancelled.load(std::memory_order_acquire))
        ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), &op);

    svc_.on_pending(&op);

    return std::noop_coroutine();
}

inline std::coroutine_handle<>
win_local_stream_socket::read_some(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    rd_.object_ref_ = detail::object_ref(this);

    auto& op = rd_;
    op.reset();
    op.is_read   = true;
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.start(token);

    svc_.work_started();

    // Closed-object contract: complete with bad_file_descriptor
    // without touching the kernel.
    if (socket_ == INVALID_SOCKET)
    {
        svc_.on_completion(&op, WSAEBADF, 0);
        return std::noop_coroutine();
    }

    capy::mutable_buffer bufs[local_stream_read_op::max_buffers];
    DWORD const wsabuf_count = static_cast<DWORD>(
        param.copy_to(bufs, local_stream_read_op::max_buffers));

    if (wsabuf_count == 0)
    {
        op.empty_buffer = true;
        svc_.on_completion(&op, 0, 0);
        return std::noop_coroutine();
    }

    WSABUF wsabufs[local_stream_read_op::max_buffers];
    for (DWORD i = 0; i < wsabuf_count; ++i)
    {
        wsabufs[i].buf = static_cast<char*>(bufs[i].data());
        wsabufs[i].len = static_cast<ULONG>(
            (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
    }

    DWORD flags = 0;

    int result = ::WSARecv(
        socket_, wsabufs, wsabuf_count, nullptr, &flags, &op, nullptr);

    if (result == SOCKET_ERROR)
    {
        DWORD err = ::WSAGetLastError();
        if (err != WSA_IO_PENDING)
        {
            svc_.on_completion(&op, err, 0);
            return std::noop_coroutine();
        }
    }

    // Must precede on_pending: once it runs another thread may
    // complete the op and recycle this impl.
    if (op.cancelled.load(std::memory_order_acquire))
        ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), &op);

    svc_.on_pending(&op);

    return std::noop_coroutine();
}

inline std::coroutine_handle<>
win_local_stream_socket::write_some(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    wr_.object_ref_ = detail::object_ref(this);

    auto& op = wr_;
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.start(token);

    svc_.work_started();

    // Closed-object contract: complete with bad_file_descriptor
    // without touching the kernel.
    if (socket_ == INVALID_SOCKET)
    {
        svc_.on_completion(&op, WSAEBADF, 0);
        return std::noop_coroutine();
    }

    capy::mutable_buffer bufs[local_stream_write_op::max_buffers];
    DWORD const wsabuf_count = static_cast<DWORD>(
        param.copy_to(bufs, local_stream_write_op::max_buffers));

    if (wsabuf_count == 0)
    {
        svc_.on_completion(&op, 0, 0);
        return std::noop_coroutine();
    }

    WSABUF wsabufs[local_stream_write_op::max_buffers];
    for (DWORD i = 0; i < wsabuf_count; ++i)
    {
        wsabufs[i].buf = static_cast<char*>(bufs[i].data());
        wsabufs[i].len = static_cast<ULONG>(
            (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
    }

    int result = ::WSASend(
        socket_, wsabufs, wsabuf_count, nullptr, 0, &op, nullptr);

    if (result == SOCKET_ERROR)
    {
        DWORD err = ::WSAGetLastError();
        if (err != WSA_IO_PENDING)
        {
            svc_.on_completion(&op, err, 0);
            return std::noop_coroutine();
        }
    }

    // Must precede on_pending: once it runs another thread may
    // complete the op and recycle this impl.
    if (op.cancelled.load(std::memory_order_acquire))
        ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), &op);

    svc_.on_pending(&op);

    return std::noop_coroutine();
}

inline std::coroutine_handle<>
win_local_stream_socket::wait(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    wait_type w,
    std::stop_token token,
    std::error_code* ec)
{
    wt_.object_ref_ = detail::object_ref(this);

    auto& op = wt_;
    op.reset();
    op.cont         = std::move(cont);
    op.ex           = d;
    op.ec_out       = ec;
    op.bytes_out    = nullptr;
    op.empty_buffer = true;
    op.w            = w;
    op.start(token);

    svc_.work_started();

    // Closed-object contract: complete with bad_file_descriptor
    // without touching the kernel or the wait reactor.
    if (socket_ == INVALID_SOCKET)
    {
        svc_.on_completion(&op, WSAEBADF, 0);
        return std::noop_coroutine();
    }

    if (w == wait_type::read)
    {
        // Zero-byte WSARecv — completes when data is available
        // without consuming any bytes.
        WSABUF wsabuf{0, nullptr};
        DWORD flags = 0;

        int result =
            ::WSARecv(socket_, &wsabuf, 1, nullptr, &flags, &op, nullptr);

        if (result == SOCKET_ERROR)
        {
            DWORD err = ::WSAGetLastError();
            if (err != WSA_IO_PENDING)
            {
                svc_.on_completion(&op, err, 0);
                return std::noop_coroutine();
            }
        }

        // Must precede on_pending: once it runs another thread may
        // complete the op and recycle this impl.
        if (op.cancelled.load(std::memory_order_acquire))
            ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), &op);

        svc_.on_pending(&op);

        return std::noop_coroutine();
    }

    // wait_type::write and wait_type::error: route through the
    // auxiliary poll reactor. There is no overlapped primitive for
    // "the send buffer has room" that does not also transfer bytes,
    // and a write wait must report real writability.
    svc_.scheduler().wait_reactor().register_wait(socket_, w, &op);
    return std::noop_coroutine();
}

inline void
win_local_stream_socket::cancel() noexcept
{
    {
        std::lock_guard<win_mutex> lock(socket_mutex_);
        if (socket_ != INVALID_SOCKET)
        {
            ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), nullptr);
        }
    }

    conn_.request_cancel();
    rd_.request_cancel();
    wr_.request_cancel();
    wt_.request_cancel();
    svc_.scheduler().cancel_wait(&wt_);
}

inline void
win_local_stream_socket::close_socket() noexcept
{
    if (socket_.load(std::memory_order_relaxed) == INVALID_SOCKET &&
        !wt_.in_wait_reactor_.load(std::memory_order_acquire))
        return;

    // Flag every op cancelled before closing so a closesocket-delivered
    // ERROR_NETNAME_DELETED is short-circuited to canceled rather than mapped
    // to connection_reset by iocp_make_err (see win_tcp_socket close_socket).
    conn_.request_cancel();
    rd_.request_cancel();
    wr_.request_cancel();
    wt_.request_cancel();
    if (wt_.in_wait_reactor_.exchange(false, std::memory_order_acq_rel))
        svc_.scheduler().cancel_wait(&wt_);

    std::lock_guard<win_mutex> lock(socket_mutex_);
    SOCKET const s = socket_.load(std::memory_order_relaxed);
    if (s != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
        ::closesocket(s);
        socket_.store(INVALID_SOCKET, std::memory_order_relaxed);
    }

    bound_           = false;
    local_endpoint_  = corosio::local_endpoint{};
    remote_endpoint_ = corosio::local_endpoint{};
}

inline std::error_code
win_local_stream_socket::shutdown(
    local_stream_socket::shutdown_type what) noexcept
{
    int how;
    switch (what)
    {
    case local_stream_socket::shutdown_receive:
        how = SD_RECEIVE;
        break;
    case local_stream_socket::shutdown_send:
        how = SD_SEND;
        break;
    case local_stream_socket::shutdown_both:
        how = SD_BOTH;
        break;
    default:
        return make_err(WSAEINVAL);
    }
    if (::shutdown(socket_, how) != 0)
        return make_err(WSAGetLastError());
    return {};
}

inline native_handle_type
win_local_stream_socket::native_handle() const noexcept
{
    return static_cast<native_handle_type>(
        socket_.load(std::memory_order_relaxed));
}

inline native_handle_type
win_local_stream_socket::release_socket() noexcept
{
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<win_mutex> lock(socket_mutex_);
        s = socket_.load(std::memory_order_relaxed);
        if (s != INVALID_SOCKET)
        {
            conn_.request_cancel();
            rd_.request_cancel();
            wr_.request_cancel();
            wt_.request_cancel();
            ::CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
            // Sever the port association so the descriptor can be
            // adopted again; best-effort, the caller keeps a working
            // socket either way.
            dissociate_from_iocp(s);
            socket_.store(INVALID_SOCKET, std::memory_order_relaxed);
            bound_           = false;
            local_endpoint_  = corosio::local_endpoint{};
            remote_endpoint_ = corosio::local_endpoint{};
        }
    }
    if (s != INVALID_SOCKET &&
        wt_.in_wait_reactor_.exchange(false, std::memory_order_acq_rel))
        svc_.scheduler().cancel_wait(&wt_);
    return static_cast<native_handle_type>(s);
}

inline std::error_code
win_local_stream_socket::set_option(
    int level, int optname, void const* data, std::size_t size) noexcept
{
    if (::setsockopt(
            socket_, level, optname, reinterpret_cast<char const*>(data),
            static_cast<int>(size)) != 0)
        return make_err(WSAGetLastError());
    return {};
}

inline std::error_code
win_local_stream_socket::get_option(
    int level, int optname, void* data, std::size_t* size) const noexcept
{
    int len = static_cast<int>(*size);
    if (::getsockopt(
            socket_, level, optname, reinterpret_cast<char*>(data), &len) != 0)
        return make_err(WSAGetLastError());
    *size = static_cast<std::size_t>(len);
    return {};
}

inline corosio::local_endpoint
win_local_stream_socket::local_endpoint() const noexcept
{
    std::lock_guard<win_mutex> lock(socket_mutex_);
    return local_endpoint_;
}

inline corosio::local_endpoint
win_local_stream_socket::remote_endpoint() const noexcept
{
    std::lock_guard<win_mutex> lock(socket_mutex_);
    return remote_endpoint_;
}

inline void
win_local_stream_socket::retire() noexcept
{
    svc_.pool_.recycle(this);
}

// ============================================================
// win_local_stream_service
// ============================================================

inline win_local_stream_service::win_local_stream_service(
    capy::execution_context& ctx)
    : tcp_svc_(ctx.use_service<win_tcp_service>())
    , sched_(ctx.use_service<win_scheduler>())
    , iocp_(sched_.native_handle())
{
}

inline void
win_local_stream_service::shutdown()
{
    pool_.shutdown(
        [](win_local_stream_socket* impl) { impl->close_socket(); });

    acceptor_pool_.shutdown(
        [](win_local_stream_acceptor* impl) { impl->close_socket(); });
}

inline io_object::implementation*
win_local_stream_service::construct()
{
    return pool_.acquire(*this);
}

inline void
win_local_stream_service::destroy(io_object::implementation* p)
{
    if (!p)
        return;
    auto* s = static_cast<win_local_stream_socket*>(p);
    s->close_socket();
    release(s);
}

inline void
win_local_stream_service::close(io_object::handle& h)
{
    static_cast<win_local_stream_socket*>(h.get())->close_socket();
}

inline std::error_code
win_local_stream_service::open_socket(
    local_stream_socket::implementation& impl,
    int family,
    int type,
    int protocol)
{
    auto& sock = static_cast<win_local_stream_socket&>(impl);
    return open_socket_internal(sock, family, type, protocol);
}

inline std::error_code
win_local_stream_service::assign_socket(
    local_stream_socket::implementation& impl, native_handle_type fd)
{
    auto& sock = static_cast<win_local_stream_socket&>(impl);

    SOCKET s = static_cast<SOCKET>(fd);
    if (s == INVALID_SOCKET)
        return make_err(WSAENOTSOCK);

    // SO_PROTOCOL_INFOW works on an unbound socket, unlike getsockname
    // (WSAEINVAL until bind/connect names it) -- connect_pair hands in
    // a socket that reached connected state without an explicit bind.
    WSAPROTOCOL_INFOW proto_info{};
    int proto_len = sizeof(proto_info);
    if (::getsockopt(
            s, SOL_SOCKET, SO_PROTOCOL_INFOW,
            reinterpret_cast<char*>(&proto_info), &proto_len) != 0)
        return make_err(::WSAGetLastError());
    if (proto_info.iAddressFamily != AF_UNIX)
        return make_err(WSAEAFNOSUPPORT);
    if (proto_info.iSocketType != SOCK_STREAM)
        return make_err(WSAEPROTOTYPE);

    if (has_skip_on_success(reinterpret_cast<HANDLE>(s)))
        return std::make_error_code(std::errc::operation_not_supported);

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(s), static_cast<HANDLE>(iocp_), key_io, 0);
    if (result == nullptr)
        return make_err(::GetLastError());

    sock.socket_ = s;

    sockaddr_storage local{};
    int local_len = sizeof(local);
    corosio::local_endpoint lep{}, rep{};
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &local_len) == 0)
    {
        lep         = from_sockaddr_local(local, static_cast<socklen_t>(local_len));
        sock.bound_ = true;
    }
    sockaddr_storage remote{};
    int remote_len = sizeof(remote);
    if (::getpeername(s, reinterpret_cast<sockaddr*>(&remote), &remote_len) ==
        0)
        rep = from_sockaddr_local(remote, static_cast<socklen_t>(remote_len));
    sock.local_endpoint_  = lep;
    sock.remote_endpoint_ = rep;
    return {};
}

inline std::error_code
win_local_stream_service::open_socket_internal(
    win_local_stream_socket& impl, int family, int type, int protocol)
{
    impl.close_socket();

    SOCKET sock =
        ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED);

    if (sock == INVALID_SOCKET)
        return make_err(::WSAGetLastError());

    // No IPV6_V6ONLY for AF_UNIX

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sock), static_cast<HANDLE>(iocp_), key_io, 0);

    if (result == nullptr)
    {
        DWORD dwError = ::GetLastError();
        ::closesocket(sock);
        return make_err(dwError);
    }

    impl.socket_ = sock;
    return {};
}

inline void*
win_local_stream_service::native_handle() const noexcept
{
    return iocp_;
}

inline LPFN_CONNECTEX
win_local_stream_service::connect_ex() const noexcept
{
    return tcp_svc_.connect_ex();
}

inline LPFN_ACCEPTEX
win_local_stream_service::accept_ex() const noexcept
{
    return tcp_svc_.accept_ex();
}

inline void
win_local_stream_service::post(overlapped_op* op)
{
    sched_.post(op);
}

inline void
win_local_stream_service::on_pending(overlapped_op* op) noexcept
{
    sched_.on_pending(op);
}

inline void
win_local_stream_service::on_completion(
    overlapped_op* op, DWORD error, DWORD bytes) noexcept
{
    sched_.on_completion(op, error, bytes);
}

inline void
win_local_stream_service::work_started() noexcept
{
    sched_.work_started();
}

inline void
win_local_stream_service::work_finished() noexcept
{
    sched_.work_finished();
}

inline win_local_stream_acceptor*
win_local_stream_service::acquire_acceptor_impl()
{
    return acceptor_pool_.acquire(*this);
}

inline std::error_code
win_local_stream_service::open_acceptor_socket(
    win_local_stream_acceptor& impl, int family, int type, int protocol)
{
    impl.close_socket();

    SOCKET sock =
        ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED);

    if (sock == INVALID_SOCKET)
        return make_err(::WSAGetLastError());

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sock), static_cast<HANDLE>(iocp_), key_io, 0);

    if (result == nullptr)
    {
        DWORD dwError = ::GetLastError();
        ::closesocket(sock);
        return make_err(dwError);
    }

    impl.socket_ = sock;
    return {};
}

inline std::error_code
win_local_stream_service::assign_acceptor_socket(
    win_local_stream_acceptor& impl, native_handle_type fd)
{
    SOCKET sock = static_cast<SOCKET>(fd);
    if (sock == INVALID_SOCKET)
        return make_err(WSAENOTSOCK);

    // SO_PROTOCOL_INFOW works on an unbound socket, unlike getsockname
    // (WSAEINVAL until bind names it).
    WSAPROTOCOL_INFOW proto_info{};
    int proto_len = sizeof(proto_info);
    if (::getsockopt(
            sock, SOL_SOCKET, SO_PROTOCOL_INFOW,
            reinterpret_cast<char*>(&proto_info), &proto_len) != 0)
        return make_err(::WSAGetLastError());
    if (proto_info.iAddressFamily != AF_UNIX)
        return make_err(WSAEAFNOSUPPORT);
    if (proto_info.iSocketType != SOCK_STREAM)
        return make_err(WSAEPROTOTYPE);

    if (has_skip_on_success(reinterpret_cast<HANDLE>(sock)))
        return std::make_error_code(std::errc::operation_not_supported);

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sock), static_cast<HANDLE>(iocp_), key_io, 0);
    if (result == nullptr)
        return make_err(::GetLastError());

    impl.socket_ = sock;

    sockaddr_storage local{};
    int local_len = sizeof(local);
    corosio::local_endpoint lep{};
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&local), &local_len) ==
        0)
        lep = from_sockaddr_local(local, static_cast<socklen_t>(local_len));
    impl.set_local_endpoint(lep);

    return {};
}

inline std::error_code
win_local_stream_service::bind_acceptor(
    win_local_stream_acceptor& impl, corosio::local_endpoint ep)
{
    // Reject abstract sockets on Windows
    if (ep.is_abstract())
        return std::make_error_code(std::errc::operation_not_supported);

    SOCKET sock = impl.socket_;

    sockaddr_storage storage{};
    socklen_t addrlen = detail::to_sockaddr(ep, storage);
    if (::bind(
            sock, reinterpret_cast<sockaddr*>(&storage),
            static_cast<int>(addrlen)) == SOCKET_ERROR)
        return make_err(::WSAGetLastError());

    impl.set_local_endpoint(ep);
    return {};
}

inline std::error_code
win_local_stream_service::listen_acceptor(
    win_local_stream_acceptor& impl, int backlog)
{
    SOCKET sock = impl.socket_;

    if (::listen(sock, backlog) == SOCKET_ERROR)
        return make_err(::WSAGetLastError());

    return {};
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_LOCAL_STREAM_SERVICE_HPP
