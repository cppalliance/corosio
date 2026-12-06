//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX || BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/detail/local_stream_service.hpp>

#include "src/detail/use_backend_service.hpp"
#include <boost/corosio/native/detail/make_err.hpp>

#if BOOST_COROSIO_POSIX
#include <sys/ioctl.h>
#include <sys/socket.h>
#elif BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#endif

namespace boost::corosio {

// IOCP local stream socket notes (for future maintainers):
// - Mirrors win_tcp_socket: WSABUF arrays live on the stack of read_some and
//   write_some, socket_ is std::atomic<SOCKET> for lock-free native_handle() /
//   is_open(), and close_socket() short-circuits on INVALID_SOCKET and skips
//   win_wait_reactor::cancel_wait() unless wt_.in_wait_reactor_ was armed.

local_stream_socket::~local_stream_socket()
{
    close();
}

local_stream_socket::local_stream_socket(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<
              detail::local_stream_service_of,
              detail::local_stream_service>(ctx)))
{
}

std::error_code
local_stream_socket::open() noexcept
{
    if (is_open())
        return {};
    return open_for_family(AF_UNIX, SOCK_STREAM, 0);
}

std::error_code
local_stream_socket::open_for_family(
    int family, int type, int protocol) noexcept
{
    auto& svc = static_cast<detail::local_stream_service&>(h_.service());
    std::error_code ec = svc.open_socket(
        static_cast<local_stream_socket::implementation&>(*h_.get()), family,
        type, protocol);
    return ec;
}

void
local_stream_socket::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

void
local_stream_socket::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

std::error_code
local_stream_socket::shutdown(shutdown_type what) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
    return get().shutdown(what);
}

std::error_code
local_stream_socket::assign(native_handle_type fd) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
    auto& svc = static_cast<detail::local_stream_service&>(h_.service());
    std::error_code ec = svc.assign_socket(
        static_cast<local_stream_socket::implementation&>(*h_.get()), fd);
    return ec;
}

native_handle_type
local_stream_socket::native_handle() const noexcept
{
    if (!is_open())
#if BOOST_COROSIO_HAS_IOCP
        return ~native_handle_type(0);
#else
        return -1;
#endif
    return get().native_handle();
}

capy::results<native_handle_type>
local_stream_socket::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return {std::error_code{}, get().release_socket()};
}

capy::results<std::size_t>
local_stream_socket::available() const noexcept
{
    if (!is_open())
        return {make_error_code(std::errc::bad_file_descriptor), 0};
#if BOOST_COROSIO_HAS_IOCP
    u_long value = 0;
    if (::ioctlsocket(static_cast<SOCKET>(native_handle()), FIONREAD, &value) !=
        0)
        return {
            detail::make_err(static_cast<unsigned long>(::WSAGetLastError())),
            0};
    return {std::error_code{}, static_cast<std::size_t>(value)};
#else
    int value = 0;
    if (::ioctl(native_handle(), FIONREAD, &value) < 0)
        return {detail::make_err(errno), 0};
    return {std::error_code{}, static_cast<std::size_t>(value)};
#endif
}

local_endpoint
local_stream_socket::local_endpoint() const noexcept
{
    if (!is_open())
        return corosio::local_endpoint{};
    return get().local_endpoint();
}

local_endpoint
local_stream_socket::remote_endpoint() const noexcept
{
    if (!is_open())
        return corosio::local_endpoint{};
    return get().remote_endpoint();
}

} // namespace boost::corosio

#endif // BOOST_COROSIO_POSIX || BOOST_COROSIO_HAS_IOCP
