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

#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_tcp_acceptor_service.hpp>
#else
#include <boost/corosio/detail/tcp_acceptor_service.hpp>
#include <boost/corosio/detail/tcp_service.hpp>
#endif

#include <boost/corosio/detail/except.hpp>

#include "src/detail/open_listener.hpp"
#include "src/detail/use_backend_service.hpp"

namespace boost::corosio {

namespace {

// IOCP accept completion notes (for future maintainers):
// - AcceptEx writes both the local and remote sockaddr structures into
//   accept_op::addr_buf before completing. accept_op::do_complete parses those
//   addresses in user space with GetAcceptExSockaddrs (matching Boost.Asio's
//   complete_iocp_accept) rather than issuing getsockname() and getpeername()
//   syscalls on every accepted connection, and populates peer_wrapper's
//   endpoints directly before publishing peer_wrapper to *impl_out.
// - SO_UPDATE_ACCEPT_CONTEXT is still set on the accepted socket so shutdown(),
//   socket option queries, and native handle inspection work as expected.
#if BOOST_COROSIO_HAS_IOCP
using tcp_peer_service = detail::win_tcp_service;
#else
using tcp_peer_service = detail::tcp_service;
#endif

void
open_listener_or_throw(tcp_acceptor& acc, endpoint ep, int backlog)
{
    if (auto ec = detail::open_listener(acc, ep, backlog))
        detail::throw_system_error(ec, "tcp_acceptor");
}

} // namespace

tcp_acceptor::~tcp_acceptor()
{
    close();
}

tcp_acceptor::tcp_acceptor(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<
              detail::tcp_acceptor_service_of,
#if BOOST_COROSIO_HAS_IOCP
              detail::win_tcp_acceptor_service
#else
              detail::tcp_acceptor_service
#endif
              >(ctx)))
{
}

tcp_acceptor::tcp_acceptor(
    capy::execution_context& ctx, endpoint ep, int backlog)
    : tcp_acceptor(ctx)
{
    open_listener_or_throw(*this, ep, backlog);
}

tcp_acceptor::tcp_acceptor(handle h, endpoint ep, int backlog)
    : tcp_acceptor(std::move(h))
{
    open_listener_or_throw(*this, ep, backlog);
}

std::error_code
tcp_acceptor::open(family f) noexcept
{
    if (is_open())
        return {};

#if BOOST_COROSIO_HAS_IOCP
    auto& svc = static_cast<detail::win_tcp_acceptor_service&>(h_.service());
#else
    auto& svc = static_cast<detail::tcp_acceptor_service&>(h_.service());
#endif
    std::error_code ec = svc.open_acceptor_socket(
        *static_cast<tcp_acceptor::implementation*>(h_.get()),
        detail::native_family(f), SOCK_STREAM, IPPROTO_TCP);
    return ec;
}

std::error_code
tcp_acceptor::assign(native_handle_type fd) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
#if BOOST_COROSIO_HAS_IOCP
    auto& svc = static_cast<detail::win_tcp_acceptor_service&>(h_.service());
#else
    auto& svc = static_cast<detail::tcp_acceptor_service&>(h_.service());
#endif
    std::error_code ec = svc.assign_socket(
        *static_cast<tcp_acceptor::implementation*>(h_.get()), fd);
    return ec;
}

capy::results<native_handle_type>
tcp_acceptor::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return {std::error_code{}, get().release_socket()};
}

native_handle_type
tcp_acceptor::native_handle() const noexcept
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

std::error_code
tcp_acceptor::bind(endpoint ep) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
#if BOOST_COROSIO_HAS_IOCP
    auto& svc = static_cast<detail::win_tcp_acceptor_service&>(h_.service());
#else
    auto& svc = static_cast<detail::tcp_acceptor_service&>(h_.service());
#endif
    return svc.bind_acceptor(
        *static_cast<tcp_acceptor::implementation*>(h_.get()), ep);
}

std::error_code
tcp_acceptor::listen(int backlog) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
#if BOOST_COROSIO_HAS_IOCP
    auto& svc = static_cast<detail::win_tcp_acceptor_service&>(h_.service());
#else
    auto& svc = static_cast<detail::tcp_acceptor_service&>(h_.service());
#endif
    return svc.listen_acceptor(
        *static_cast<tcp_acceptor::implementation*>(h_.get()), backlog);
}

void
tcp_acceptor::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

void
tcp_acceptor::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

endpoint
tcp_acceptor::local_endpoint() const noexcept
{
    if (!is_open())
        return endpoint{};
    return get().local_endpoint();
}

capy::results<tcp_socket>
tcp_acceptor::take_peer(
    tcp_acceptor& acc,
    std::error_code ec,
    io_object::implementation*& impl) noexcept
{
    if (ec || !impl)
        return {ec, tcp_socket()};

    auto& ctx = acc.context();
    return {
        ec,
        tcp_socket(handle(
            ctx,
            detail::use_backend_service<
                detail::tcp_service_of, tcp_peer_service>(ctx),
            std::exchange(impl, nullptr)))};
}

void
tcp_acceptor::discard_peer(
    tcp_acceptor& acc, io_object::implementation* impl) noexcept
{
    // Its own handle closes and releases the peer, as the socket the
    // awaiter would have received does.
    auto& ctx = acc.context();
    handle h(
        ctx,
        detail::use_backend_service<detail::tcp_service_of, tcp_peer_service>(
            ctx),
        impl);
}

} // namespace boost::corosio
