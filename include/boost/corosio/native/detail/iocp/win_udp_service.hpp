//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/udp_service.hpp>

#include <boost/corosio/native/detail/iocp/win_dissociate.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/corosio/native/detail/iocp/win_udp_socket.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_wsa_init.hpp>

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/msg_flags.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>

#include <algorithm>
#include <cstring>

#include <ws2tcpip.h>

namespace boost::corosio::detail {

/** IOCP UDP service implementation.

    Inherits from udp_service to enable runtime polymorphism.
    Uses key_type = udp_service for service lookup.
*/
class BOOST_COROSIO_DECL win_udp_service final
    : private win_wsa_init
    , public udp_service
{
    friend class win_udp_socket;

public:
    inline io_object::implementation* construct() override;

    inline void destroy(io_object::implementation* p) override;

    inline void close(io_object::handle& h) override;

    inline explicit win_udp_service(capy::execution_context& ctx);

    win_udp_service(win_udp_service const&)            = delete;
    win_udp_service& operator=(win_udp_service const&) = delete;

    inline void shutdown() override;

    inline std::error_code open_datagram_socket(
        udp_socket::implementation& impl,
        int family,
        int type,
        int protocol) override;
    inline std::error_code assign_socket(
        udp_socket::implementation& impl, native_handle_type fd) override;
    inline std::error_code
    bind_datagram(udp_socket::implementation& impl, endpoint ep) override;

    inline std::error_code
    open_socket(win_udp_socket& impl, int family, int type, int protocol);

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
    win_scheduler& sched_;
    void* iocp_;
    BOOST_COROSIO_MSVC_WARNING_PUSH
    BOOST_COROSIO_MSVC_WARNING_DISABLE(4251) // detail:: members, dll-interface
    object_pool<win_udp_socket> pool_;
    BOOST_COROSIO_MSVC_WARNING_POP
};

// Operation constructors

inline send_to_op::send_to_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline recv_from_op::recv_from_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline udp_connect_op::udp_connect_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline udp_send_op::udp_send_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline udp_recv_op::udp_recv_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

inline udp_wait_op::udp_wait_op(win_udp_socket& internal_) noexcept
    : overlapped_op(&do_complete)
    , internal(internal_)
{
    cancel_func_ = &do_cancel_impl;
}

// Cancellation functions

inline void
send_to_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<send_to_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
recv_from_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<recv_from_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

// send_to_op completion handler

inline void
send_to_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<send_to_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

// recv_from_op completion handler

inline void
recv_from_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<recv_from_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    op->stop_cb.reset();

    // Extract source endpoint on success
    bool const is_cancelled = op->cancelled.load(std::memory_order_acquire);
    bool const success      = (op->dwError == 0 && !is_cancelled);
    if (success && op->source_out)
    {
        *op->source_out = from_sockaddr(op->source_storage);
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler(is_cancelled);
}

// Connected-mode cancellation

inline void
udp_connect_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<udp_connect_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
}

inline void
udp_send_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<udp_send_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
udp_recv_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<udp_recv_op*>(base);
    op->cancelled.store(true, std::memory_order_release);
    std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
    if (op->internal.socket_ != INVALID_SOCKET)
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(op->internal.socket_.load(std::memory_order_relaxed)), op);
    }
}

inline void
udp_wait_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<udp_wait_op*>(base);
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

// Connected-mode completion handlers

inline void
udp_connect_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<udp_connect_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    op->stop_cb.reset();

    // Cache endpoints on success
    bool const is_cancelled = op->cancelled.load(std::memory_order_acquire);
    bool const success      = (op->dwError == 0 && !is_cancelled);
    if (success)
    {
        std::lock_guard<win_mutex> lock(op->internal.socket_mutex_);
        if (op->internal.socket_ != INVALID_SOCKET)
        {
            sockaddr_storage local_storage{};
            int local_len = sizeof(local_storage);
            if (::getsockname(
                    op->internal.socket_,
                    reinterpret_cast<sockaddr*>(&local_storage),
                    &local_len) == 0)
                op->internal.local_endpoint_ = from_sockaddr(local_storage);
            op->internal.remote_endpoint_ = op->target_endpoint;
        }
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler(is_cancelled);
}

inline void
udp_send_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<udp_send_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

inline void
udp_recv_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<udp_recv_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

inline void
udp_wait_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<udp_wait_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

// win_udp_socket

inline win_udp_socket::win_udp_socket(win_udp_service& svc) noexcept
    : svc_(svc)
    , wr_(*this)
    , rd_(*this)
    , conn_(*this)
    , send_wr_(*this)
    , recv_rd_(*this)
    , wt_(*this)
{
    socket_mutex_.set_enabled(svc_.scheduler().io_locking_enabled());
}

inline void
win_udp_socket::reuse() noexcept
{
    BOOST_COROSIO_ASSERT(socket_ == INVALID_SOCKET);
    BOOST_COROSIO_ASSERT(family_ == AF_UNSPEC);
    // A connect completing on another thread while the socket closed
    // can still have written these.
    local_endpoint_  = endpoint{};
    remote_endpoint_ = endpoint{};
    BOOST_COROSIO_ASSERT(!wr_.stop_cb);
    BOOST_COROSIO_ASSERT(!rd_.stop_cb);
    BOOST_COROSIO_ASSERT(!conn_.stop_cb);
    BOOST_COROSIO_ASSERT(!send_wr_.stop_cb);
    BOOST_COROSIO_ASSERT(!recv_rd_.stop_cb);
    BOOST_COROSIO_ASSERT(!wt_.stop_cb);
}

inline native_handle_type
win_udp_socket::native_handle() const noexcept
{
    return static_cast<native_handle_type>(
        socket_.load(std::memory_order_relaxed));
}

inline endpoint
win_udp_socket::local_endpoint() const noexcept
{
    std::lock_guard<win_mutex> lock(socket_mutex_);
    return local_endpoint_;
}

inline endpoint
win_udp_socket::remote_endpoint() const noexcept
{
    std::lock_guard<win_mutex> lock(socket_mutex_);
    return remote_endpoint_;
}

inline std::coroutine_handle<>
win_udp_socket::send_to(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    endpoint dest,
    int flags,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    // Keep this socket alive during I/O
    wr_.object_ref_ = detail::object_ref(this);

    auto& op = wr_;
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.start(token);

    svc_.work_started();

    // Prepare buffers and destination address on the stack
    capy::mutable_buffer bufs[send_to_op::max_buffers];
    DWORD wsabuf_count =
        static_cast<DWORD>(param.copy_to(bufs, send_to_op::max_buffers));

    WSABUF wsabufs[send_to_op::max_buffers];
    if (wsabuf_count == 0)
    {
        wsabufs[0].buf = nullptr;
        wsabufs[0].len = 0;
        wsabuf_count   = 1;
    }
    else
    {
        for (DWORD i = 0; i < wsabuf_count; ++i)
        {
            wsabufs[i].buf = static_cast<char*>(bufs[i].data());
            wsabufs[i].len = static_cast<ULONG>(
                (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
        }
    }

    sockaddr_storage dest_storage{};
    int const dest_len =
        static_cast<int>(to_sockaddr(dest, family_, dest_storage));

    int result = ::WSASendTo(
        socket_, wsabufs, wsabuf_count, nullptr,
        static_cast<DWORD>(to_native_msg_flags(flags)),
        reinterpret_cast<sockaddr*>(&dest_storage), dest_len, &op,
        nullptr);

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
win_udp_socket::recv_from(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    endpoint* source,
    int flags,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    // Keep this socket alive during I/O
    rd_.object_ref_ = detail::object_ref(this);

    auto& op = rd_;
    op.reset();
    op.cont       = std::move(cont);
    op.ex         = d;
    op.ec_out     = ec;
    op.bytes_out  = bytes_out;
    op.source_out = source;
    op.start(token);

    svc_.work_started();

    // Prepare buffers on the stack; source_storage/source_len remain in op
    // because WSARecvFrom writes them upon completion.
    capy::mutable_buffer bufs[recv_from_op::max_buffers];
    DWORD wsabuf_count =
        static_cast<DWORD>(param.copy_to(bufs, recv_from_op::max_buffers));

    WSABUF wsabufs[recv_from_op::max_buffers];
    if (wsabuf_count == 0)
    {
        wsabufs[0].buf = nullptr;
        wsabufs[0].len = 0;
        wsabuf_count   = 1;
    }
    else
    {
        for (DWORD i = 0; i < wsabuf_count; ++i)
        {
            wsabufs[i].buf = static_cast<char*>(bufs[i].data());
            wsabufs[i].len = static_cast<ULONG>(
                (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
        }
    }

    DWORD recv_flags = static_cast<DWORD>(to_native_msg_flags(flags));
    std::memset(&op.source_storage, 0, sizeof(op.source_storage));
    op.source_len = sizeof(op.source_storage);

    int result = ::WSARecvFrom(
        socket_, wsabufs, wsabuf_count, nullptr, &recv_flags,
        reinterpret_cast<sockaddr*>(&op.source_storage), &op.source_len, &op,
        nullptr);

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

// UDP connect is synchronous on Windows
inline std::coroutine_handle<>
win_udp_socket::connect(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    endpoint ep,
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

    sockaddr_storage storage{};
    socklen_t addrlen = detail::to_sockaddr(ep, family_, storage);
    int result        = ::WSAConnect(
        socket_, reinterpret_cast<sockaddr*>(&storage),
        static_cast<int>(addrlen), nullptr, nullptr, nullptr, nullptr);

    if (result == SOCKET_ERROR)
        svc_.on_completion(&op, ::WSAGetLastError(), 0);
    else
        svc_.on_completion(&op, 0, 0);

    return std::noop_coroutine();
}

inline std::coroutine_handle<>
win_udp_socket::send(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    int flags,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    send_wr_.object_ref_ = detail::object_ref(this);

    auto& op = send_wr_;
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.start(token);

    svc_.work_started();

    capy::mutable_buffer bufs[udp_send_op::max_buffers];
    DWORD wsabuf_count =
        static_cast<DWORD>(param.copy_to(bufs, udp_send_op::max_buffers));

    WSABUF wsabufs[udp_send_op::max_buffers];
    if (wsabuf_count == 0)
    {
        wsabufs[0].buf = nullptr;
        wsabufs[0].len = 0;
        wsabuf_count   = 1;
    }
    else
    {
        for (DWORD i = 0; i < wsabuf_count; ++i)
        {
            wsabufs[i].buf = static_cast<char*>(bufs[i].data());
            wsabufs[i].len = static_cast<ULONG>(
                (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
        }
    }

    int result = ::WSASend(
        socket_, wsabufs, wsabuf_count, nullptr,
        static_cast<DWORD>(to_native_msg_flags(flags)), &op, nullptr);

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
win_udp_socket::recv(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    buffer_param param,
    int flags,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    recv_rd_.object_ref_ = detail::object_ref(this);

    auto& op = recv_rd_;
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = bytes_out;
    op.start(token);

    svc_.work_started();

    capy::mutable_buffer bufs[udp_recv_op::max_buffers];
    DWORD wsabuf_count =
        static_cast<DWORD>(param.copy_to(bufs, udp_recv_op::max_buffers));

    WSABUF wsabufs[udp_recv_op::max_buffers];
    if (wsabuf_count == 0)
    {
        wsabufs[0].buf = nullptr;
        wsabufs[0].len = 0;
        wsabuf_count   = 1;
    }
    else
    {
        for (DWORD i = 0; i < wsabuf_count; ++i)
        {
            wsabufs[i].buf = static_cast<char*>(bufs[i].data());
            wsabufs[i].len = static_cast<ULONG>(
                (std::min)(bufs[i].size(), std::size_t(0x7fffffff)));
        }
    }

    DWORD recv_flags = static_cast<DWORD>(to_native_msg_flags(flags));

    int result = ::WSARecv(
        socket_, wsabufs, wsabuf_count, nullptr, &recv_flags, &op, nullptr);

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
win_udp_socket::wait(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    wait_type w,
    std::stop_token token,
    std::error_code* ec)
{
    wt_.object_ref_ = detail::object_ref(this);

    auto& op = wt_;
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = nullptr;
    op.start(token);

    svc_.work_started();

    // Closed-object contract: complete with bad_file_descriptor
    // without touching the kernel or the wait reactor.
    if (socket_ == INVALID_SOCKET)
    {
        svc_.on_completion(&op, WSAEBADF, 0);
        return std::noop_coroutine();
    }

    // Every datagram wait routes through the auxiliary select
    // reactor: there's no IOCP-native primitive for "datagram
    // readable without dequeuing the message" (zero-byte WSARecvFrom
    // would discard the next datagram), wait_write must report real
    // writability rather than transfer bytes, and wait_error needs
    // the reactor for the kernel-error signal in any case.
    svc_.scheduler().wait_reactor().register_wait(socket_, w, &op);
    return std::noop_coroutine();
}

inline void
win_udp_socket::cancel() noexcept
{
    {
        std::lock_guard<win_mutex> lock(socket_mutex_);
        if (socket_ != INVALID_SOCKET)
        {
            ::CancelIoEx(reinterpret_cast<HANDLE>(socket_.load(std::memory_order_relaxed)), nullptr);
        }
    }

    wr_.request_cancel();
    rd_.request_cancel();
    conn_.request_cancel();
    send_wr_.request_cancel();
    recv_rd_.request_cancel();
    wt_.request_cancel();
    svc_.scheduler().cancel_wait(&wt_);
}

inline void
win_udp_socket::close_socket() noexcept
{
    if (socket_.load(std::memory_order_relaxed) == INVALID_SOCKET &&
        !wt_.in_wait_reactor_.load(std::memory_order_acquire))
        return;

    // Flag every op cancelled before closing so a closesocket-delivered
    // ERROR_NETNAME_DELETED is short-circuited to canceled rather than mapped
    // to connection_reset by iocp_make_err (see win_tcp_socket close_socket).
    wr_.request_cancel();
    rd_.request_cancel();
    conn_.request_cancel();
    send_wr_.request_cancel();
    recv_rd_.request_cancel();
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

    family_ = AF_UNSPEC;

    local_endpoint_  = endpoint{};
    remote_endpoint_ = endpoint{};
}

inline std::error_code
win_udp_socket::shutdown(udp_socket::shutdown_type what) noexcept
{
    int how;
    switch (what)
    {
    case udp_socket::shutdown_receive:
        how = SD_RECEIVE;
        break;
    case udp_socket::shutdown_send:
        how = SD_SEND;
        break;
    case udp_socket::shutdown_both:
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
win_udp_socket::release_socket() noexcept
{
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<win_mutex> lock(socket_mutex_);
        s = socket_.load(std::memory_order_relaxed);
        if (s != INVALID_SOCKET)
        {
            wr_.request_cancel();
            rd_.request_cancel();
            conn_.request_cancel();
            send_wr_.request_cancel();
            recv_rd_.request_cancel();
            wt_.request_cancel();
            ::CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
            dissociate_from_iocp(s);
            socket_.store(INVALID_SOCKET, std::memory_order_relaxed);
            family_          = AF_UNSPEC;
            local_endpoint_  = endpoint{};
            remote_endpoint_ = endpoint{};
        }
    }
    if (s != INVALID_SOCKET &&
        wt_.in_wait_reactor_.exchange(false, std::memory_order_acq_rel))
        svc_.scheduler().cancel_wait(&wt_);
    return static_cast<native_handle_type>(s);
}

inline std::error_code
win_udp_socket::set_option(
    int level, int optname, void const* data, std::size_t size) noexcept
{
    if (::setsockopt(
            socket_, level, optname, reinterpret_cast<char const*>(data),
            static_cast<int>(size)) != 0)
        return make_err(WSAGetLastError());
    return {};
}

inline std::error_code
win_udp_socket::get_option(
    int level, int optname, void* data, std::size_t* size) const noexcept
{
    int len = static_cast<int>(*size);
    if (::getsockopt(
            socket_, level, optname, reinterpret_cast<char*>(data), &len) != 0)
        return make_err(WSAGetLastError());
    *size = static_cast<std::size_t>(len);
    return {};
}

inline void
win_udp_socket::retire() noexcept
{
    svc_.pool_.recycle(this);
}

// win_udp_service

inline win_udp_service::win_udp_service(capy::execution_context& ctx)
    : sched_(ctx.use_service<win_scheduler>())
    , iocp_(sched_.native_handle())
{
}

inline void
win_udp_service::shutdown()
{
    pool_.shutdown([](win_udp_socket* impl) { impl->close_socket(); });
}

inline io_object::implementation*
win_udp_service::construct()
{
    return pool_.acquire(*this);
}

inline void
win_udp_service::destroy(io_object::implementation* p)
{
    if (!p)
        return;
    auto* s = static_cast<win_udp_socket*>(p);
    s->close_socket();
    release(s);
}

inline void
win_udp_service::close(io_object::handle& h)
{
    static_cast<win_udp_socket*>(h.get())->close_socket();
}

inline std::error_code
win_udp_service::open_socket(
    win_udp_socket& impl, int family, int type, int protocol)
{
    impl.close_socket();

    SOCKET sock =
        ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED);

    if (sock == INVALID_SOCKET)
        return make_err(::WSAGetLastError());

    if (family == AF_INET6)
    {
        DWORD one = 1;
        ::setsockopt(
            sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&one),
            sizeof(one));
    }

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(sock), static_cast<HANDLE>(iocp_), key_io, 0);

    if (result == nullptr)
    {
        DWORD dwError = ::GetLastError();
        ::closesocket(sock);
        return make_err(dwError);
    }

    impl.socket_ = sock;
    impl.family_ = family;
    return {};
}

inline std::error_code
win_udp_service::open_datagram_socket(
    udp_socket::implementation& impl, int family, int type, int protocol)
{
    auto& sock = static_cast<win_udp_socket&>(impl);
    return open_socket(sock, family, type, protocol);
}

inline std::error_code
win_udp_service::assign_socket(
    udp_socket::implementation& impl, native_handle_type fd)
{
    auto& sock = static_cast<win_udp_socket&>(impl);

    SOCKET s = static_cast<SOCKET>(fd);
    if (s == INVALID_SOCKET)
        return make_err(WSAENOTSOCK);

    // SO_PROTOCOL_INFOW works on an unbound socket, unlike getsockname
    // (WSAEINVAL until bind names it).
    WSAPROTOCOL_INFOW proto_info{};
    int proto_len = sizeof(proto_info);
    if (::getsockopt(
            s, SOL_SOCKET, SO_PROTOCOL_INFOW,
            reinterpret_cast<char*>(&proto_info), &proto_len) != 0)
        return make_err(::WSAGetLastError());
    if (proto_info.iAddressFamily != AF_INET &&
        proto_info.iAddressFamily != AF_INET6)
        return make_err(WSAEAFNOSUPPORT);
    if (proto_info.iSocketType != SOCK_DGRAM)
        return make_err(WSAEPROTOTYPE);

    if (has_skip_on_success(reinterpret_cast<HANDLE>(s)))
        return std::make_error_code(std::errc::operation_not_supported);

    HANDLE result = ::CreateIoCompletionPort(
        reinterpret_cast<HANDLE>(s), static_cast<HANDLE>(iocp_), key_io, 0);
    if (result == nullptr)
        return make_err(::GetLastError());

    sock.socket_ = s;
    sock.family_ = proto_info.iAddressFamily;

    endpoint local_ep, remote_ep;
    sockaddr_storage local_storage{};
    int local_len = sizeof(local_storage);
    if (::getsockname(
            s, reinterpret_cast<sockaddr*>(&local_storage), &local_len) == 0)
        local_ep = detail::from_sockaddr(local_storage);
    sockaddr_storage remote_storage{};
    int remote_len = sizeof(remote_storage);
    if (::getpeername(
            s, reinterpret_cast<sockaddr*>(&remote_storage), &remote_len) == 0)
        remote_ep = detail::from_sockaddr(remote_storage);
    sock.local_endpoint_  = local_ep;
    sock.remote_endpoint_ = remote_ep;

    return {};
}

inline std::error_code
win_udp_service::bind_datagram(udp_socket::implementation& impl, endpoint ep)
{
    auto& sock  = static_cast<win_udp_socket&>(impl);
    SOCKET s    = sock.socket_;

    sockaddr_storage storage{};
    socklen_t addrlen = detail::to_sockaddr(ep, storage);
    if (::bind(
            s, reinterpret_cast<sockaddr*>(&storage),
            static_cast<int>(addrlen)) == SOCKET_ERROR)
        return make_err(::WSAGetLastError());

    // Cache local endpoint (resolves ephemeral port)
    sockaddr_storage local_storage{};
    int local_len = sizeof(local_storage);
    if (::getsockname(
            s, reinterpret_cast<sockaddr*>(&local_storage), &local_len) == 0)
        sock.local_endpoint_ = detail::from_sockaddr(local_storage);

    return {};
}

inline void
win_udp_service::post(overlapped_op* op)
{
    sched_.post(op);
}

inline void
win_udp_service::on_pending(overlapped_op* op) noexcept
{
    sched_.on_pending(op);
}

inline void
win_udp_service::on_completion(
    overlapped_op* op, DWORD error, DWORD bytes) noexcept
{
    sched_.on_completion(op, error, bytes);
}

inline void
win_udp_service::work_started() noexcept
{
    sched_.work_started();
}

inline void
win_udp_service::work_finished() noexcept
{
    sched_.work_finished();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SERVICE_HPP
