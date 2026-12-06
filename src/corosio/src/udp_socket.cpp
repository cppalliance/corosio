//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/platform.hpp>

#include <boost/corosio/detail/udp_service.hpp>

#include "src/detail/use_backend_service.hpp"

namespace boost::corosio {

// IOCP datagram buffer & address lifetime notes (for future maintainers):
// - WSASendTo, WSARecvFrom, WSASend, and WSARecv consume the LPWSABUF array,
//   lpFlags, and WSASendTo's destination sockaddr synchronously during the
//   initiating call, so those structures live on the stack (saving 1,184 bytes
//   per win_udp_socket). Only WSARecvFrom's lpFrom and lpFromlen are written
//   asynchronously upon completion and must remain embedded in recv_from_op.

udp_socket::~udp_socket()
{
    close();
}

udp_socket::udp_socket(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<
              detail::udp_service_of,
              detail::udp_service>(ctx)))
{
}

std::error_code
udp_socket::open(family f) noexcept
{
    if (is_open())
        return {};
    return open_for_family(detail::native_family(f), SOCK_DGRAM, IPPROTO_UDP);
}

std::error_code
udp_socket::open_for_family(int family, int type, int protocol) noexcept
{
    auto& svc          = static_cast<detail::udp_service&>(h_.service());
    std::error_code ec = svc.open_datagram_socket(
        static_cast<udp_socket::implementation&>(*h_.get()), family, type,
        protocol);
    return ec;
}

std::error_code
udp_socket::assign(native_handle_type fd) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
    auto& svc          = static_cast<detail::udp_service&>(h_.service());
    std::error_code ec = svc.assign_socket(
        static_cast<udp_socket::implementation&>(*h_.get()), fd);
    return ec;
}

capy::results<native_handle_type>
udp_socket::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return {std::error_code{}, get().release_socket()};
}

void
udp_socket::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

std::error_code
udp_socket::bind(endpoint ep) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
    auto& svc = static_cast<detail::udp_service&>(h_.service());
    return svc.bind_datagram(
        static_cast<udp_socket::implementation&>(*h_.get()), ep);
}

std::error_code
udp_socket::shutdown(shutdown_type what) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
    return get().shutdown(what);
}

void
udp_socket::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

native_handle_type
udp_socket::native_handle() const noexcept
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
udp_socket::local_endpoint() const noexcept
{
    if (!is_open())
        return endpoint{};
    return get().local_endpoint();
}

endpoint
udp_socket::remote_endpoint() const noexcept
{
    if (!is_open())
        return endpoint{};
    return get().remote_endpoint();
}

} // namespace boost::corosio
