//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/platform.hpp>

#include "src/detail/use_backend_service.hpp"

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_tcp_acceptor_service.hpp>
#else
#include <boost/corosio/detail/tcp_service.hpp>
#endif

namespace boost::corosio {

namespace {

// IOCP socket layout & buffer notes (for future maintainers):
// - Winsock2 WSARecv and WSASend consume the LPWSABUF descriptor array and
//   lpFlags synchronously during the system call (only the user data buffers
//   themselves must remain valid until I/O completion). Keeping WSABUF[16] on
//   the stack of read_some/write_some instead of embedding it inside read_op,
//   write_op, and wait_op shrinks every win_tcp_socket by 552 bytes. (Reordering
//   socket_ ahead of conn_/rd_/wr_ after WSABUF removal was A/B tested in
//   isolation and showed no gain on http_server [-1.7% to -4.1%], because
//   keeping the embedded ops adjacent to refs_ and svc_ favors the completion
//   path where GQCS returns LPOVERLAPPED.)
// - socket_ is std::atomic<SOCKET> so native_handle() and is_open() (called on
//   every open, close, connect, and set_option) execute a lock-free relaxed
//   load, while socket_mutex_ serializes closesocket() against CancelIoEx and
//   SO_UPDATE_CONNECT_CONTEXT.
// - close_socket() short-circuits when socket_ == INVALID_SOCKET and skips
//   win_wait_reactor::cancel_wait() unless wt_.in_wait_reactor_ is set,
//   avoiding redundant atomic stores and global wait-reactor mutex locks on
//   already-closed or never-waited sockets. Explicit cancel() still routes
//   through cancel_wait() so fault tests can poke the auxiliary reactor.
#if BOOST_COROSIO_HAS_IOCP
using tcp_service_key = detail::win_tcp_service;
#else
using tcp_service_key = detail::tcp_service;
#endif

} // namespace

tcp_socket::~tcp_socket()
{
    close();
}

tcp_socket::tcp_socket(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<detail::tcp_service_of, tcp_service_key>(
              ctx)))
{
}

std::error_code
tcp_socket::open(family f) noexcept
{
    if (is_open())
        return {};
    return open_for_family(detail::native_family(f), SOCK_STREAM, IPPROTO_TCP);
}

std::error_code
tcp_socket::open_for_family(int family, int type, int protocol) noexcept
{
#if BOOST_COROSIO_HAS_IOCP
    auto& svc          = static_cast<detail::win_tcp_service&>(h_.service());
    auto& sock         = static_cast<detail::win_tcp_socket&>(*h_.get());
    std::error_code ec = svc.open_socket(sock, family, type, protocol);
#else
    auto& svc          = static_cast<detail::tcp_service&>(h_.service());
    std::error_code ec = svc.open_socket(
        static_cast<tcp_socket::implementation&>(*h_.get()), family, type,
        protocol);
#endif
    return ec;
}

std::error_code
tcp_socket::assign(native_handle_type fd) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
#if BOOST_COROSIO_HAS_IOCP
    auto& svc          = static_cast<detail::win_tcp_service&>(h_.service());
    auto& sock         = static_cast<detail::win_tcp_socket&>(*h_.get());
    std::error_code ec = svc.assign_socket(sock, fd);
#else
    auto& svc          = static_cast<detail::tcp_service&>(h_.service());
    std::error_code ec = svc.assign_socket(
        static_cast<tcp_socket::implementation&>(*h_.get()), fd);
#endif
    return ec;
}

capy::results<native_handle_type>
tcp_socket::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return {std::error_code{}, get().release_socket()};
}

std::error_code
tcp_socket::bind(endpoint ep) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
#if BOOST_COROSIO_HAS_IOCP
    auto& svc  = static_cast<detail::win_tcp_service&>(h_.service());
    auto& sock = static_cast<detail::win_tcp_socket&>(*h_.get());
    return svc.bind_socket(sock, ep);
#else
    auto& svc = static_cast<detail::tcp_service&>(h_.service());
    return svc.bind_socket(
        static_cast<tcp_socket::implementation&>(*h_.get()), ep);
#endif
}

void
tcp_socket::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

void
tcp_socket::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

std::error_code
tcp_socket::shutdown(shutdown_type what) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
    return get().shutdown(what);
}

native_handle_type
tcp_socket::native_handle() const noexcept
{
    if (!is_open())
    {
#if BOOST_COROSIO_HAS_IOCP
        return static_cast<native_handle_type>(~0ull); // INVALID_SOCKET
#else
        return -1;
#endif
    }
    return get().native_handle();
}

endpoint
tcp_socket::local_endpoint() const noexcept
{
    if (!is_open())
        return endpoint{};
    return get().local_endpoint();
}

endpoint
tcp_socket::remote_endpoint() const noexcept
{
    if (!is_open())
        return endpoint{};
    return get().remote_endpoint();
}

} // namespace boost::corosio
