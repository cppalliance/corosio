//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SOCKET_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SOCKET_HPP

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/native/detail/iocp/win_afd.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <boost/corosio/native/detail/op_cache.hpp>

#include <atomic>
#include <coroutine>
#include <mutex>

namespace boost::corosio::detail {

class win_udp_service;
class win_udp_socket;

/** Send-to operation state. */
struct send_to_op : overlapped_op
{
    static constexpr std::size_t max_buffers = 16;
    win_udp_socket& internal;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    explicit send_to_op(win_udp_socket& internal_) noexcept;
};

/** Recv-from operation state with source address capture. */
struct recv_from_op : overlapped_op
{
    static constexpr std::size_t max_buffers = 16;
    sockaddr_storage source_storage{};
    INT source_len       = sizeof(sockaddr_storage);
    endpoint* source_out = nullptr;
    win_udp_socket& internal;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    explicit recv_from_op(win_udp_socket& internal_) noexcept;
};

/** Connect operation for connected-mode UDP on IOCP. */
struct udp_connect_op : overlapped_op
{
    endpoint target_endpoint;
    win_udp_socket& internal;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    explicit udp_connect_op(win_udp_socket& internal_) noexcept;
};

/** Connected send operation (no destination address). */
struct udp_send_op : overlapped_op
{
    static constexpr std::size_t max_buffers = 16;
    win_udp_socket& internal;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    explicit udp_send_op(win_udp_socket& internal_) noexcept;
};

/** Connected recv operation (no source address). */
struct udp_recv_op : overlapped_op
{
    static constexpr std::size_t max_buffers = 16;
    win_udp_socket& internal;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    explicit udp_recv_op(win_udp_socket& internal_) noexcept;
};

/** Datagram socket implementation for IOCP-based I/O.

    Collapses the historical internal-state/wrapper split into one
    pooled `io_object::implementation`: it both owns the native socket
    handle and pending operations, and directly implements
    `udp_socket::implementation`. `win_udp_service` recycles instances
    through its pool instead of freeing them on every close.

    @note Internal implementation detail.
*/
class win_udp_socket final
    : public udp_socket::implementation
    , public intrusive_list<win_udp_socket>::node
{
    friend class win_udp_service;
    friend struct send_to_op;
    friend struct recv_from_op;
    friend struct udp_connect_op;
    friend struct udp_send_op;
    friend struct udp_recv_op;

    win_udp_service& svc_;
    // Any number of sends and receives may be in flight; each has its
    // own record from these (guarded by socket_mutex_).
    op_cache<send_to_op> send_to_ops_;
    op_cache<recv_from_op> recv_from_ops_;
    op_cache<udp_send_op> send_ops_;
    op_cache<udp_recv_op> recv_ops_;
    udp_connect_op conn_;
    win_afd_state afd_state_;
    mutable win_mutex socket_mutex_;
    std::atomic<SOCKET> socket_{INVALID_SOCKET};
    int family_    = AF_UNSPEC;
    endpoint local_endpoint_;
    endpoint remote_endpoint_;

public:
    explicit win_udp_socket(win_udp_service& svc) noexcept;

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after `win_udp_service` is complete (needs `svc_.pool_`).
    void retire() noexcept override;

    /** Reset recycled state for reuse.

        Each op's `OVERLAPPED` fields are re-seeded by
        `overlapped_op::reset()` at its next submit, so they are not
        zeroed here.

        @pre refs_ == 0, socket closed, no op in flight.
    */
    void reuse() noexcept;

    std::coroutine_handle<> send_to(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        buffer_param buf,
        endpoint dest,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override;

    std::coroutine_handle<> recv_from(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        buffer_param buf,
        endpoint* source,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override;

    std::coroutine_handle<> connect(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        endpoint ep,
        std::stop_token token,
        std::error_code* ec) override;

    std::coroutine_handle<> send(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override;

    std::coroutine_handle<> recv(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        buffer_param buf,
        int flags,
        std::stop_token token,
        std::error_code* ec,
        std::size_t* bytes) override;

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref d,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override;

    native_handle_type native_handle() const noexcept override;

    corosio::family family() const noexcept override
    {
        // getsockname fails with WSAEINVAL on an unbound socket, so
        // the family recorded at socket creation is authoritative
        return to_family(family_);
    }

    std::error_code shutdown(udp_socket::shutdown_type what) noexcept override;

    native_handle_type release_socket() noexcept override;

    std::error_code set_option(
        int level,
        int optname,
        void const* data,
        std::size_t size) noexcept override;
    std::error_code
    get_option(int level, int optname, void* data, std::size_t* size)
        const noexcept override;

    endpoint local_endpoint() const noexcept override;
    endpoint remote_endpoint() const noexcept override;
    void cancel() noexcept override;

    void close_socket() noexcept;

private:
    /// Take a record from @p c.
    template<class Op>
    Op& acquire_op(op_cache<Op>& c) noexcept;

    /// Return a completed operation's record to its cache.
    void release_op(send_to_op& op) noexcept;
    void release_op(recv_from_op& op) noexcept;
    void release_op(udp_send_op& op) noexcept;
    void release_op(udp_recv_op& op) noexcept;

    /// Invoke @p fn on every send and receive record.
    template<class Fn>
    void for_each_io_op(Fn fn);
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_UDP_SOCKET_HPP
