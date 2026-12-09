//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/detail/except.hpp>
#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/local_stream_acceptor_service.hpp>

#include "src/detail/use_backend_service.hpp"

#include <cstring>

#if BOOST_COROSIO_POSIX
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#else
// Windows: AF_UNIX socket files are reparse points with tag
// IO_REPARSE_TAG_AF_UNIX. DeleteFileA reliably removes them;
// std::filesystem::remove via libstdc++/MS STL was observed to
// silently leave them in place on at least some Windows hosts,
// so call the Win32 API directly.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
#endif

namespace boost::corosio {

namespace {

#if !BOOST_COROSIO_POSIX
// IO_REPARSE_TAG_AF_UNIX; older SDKs and MinGW do not define it.
constexpr DWORD af_unix_reparse_tag = 0x80000023;
#endif

void
open_listener_or_throw(
    local_stream_acceptor& acc, corosio::local_endpoint ep, int backlog)
{
    if (auto ec = acc.open())
        detail::throw_system_error(ec, "local_stream_acceptor");
    if (auto ec = acc.bind(ep))
        detail::throw_system_error(ec, "local_stream_acceptor");
    if (auto ec = acc.listen(backlog))
        detail::throw_system_error(ec, "local_stream_acceptor");
}

} // namespace

local_stream_acceptor::~local_stream_acceptor()
{
    close();
}

local_stream_acceptor::local_stream_acceptor(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<
              detail::local_stream_acceptor_service_of,
              detail::local_stream_acceptor_service>(ctx)))
    , ctx_(ctx)
{
}

local_stream_acceptor::local_stream_acceptor(
    capy::execution_context& ctx, corosio::local_endpoint ep, int backlog)
    : local_stream_acceptor(ctx)
{
    open_listener_or_throw(*this, ep, backlog);
}

local_stream_acceptor::local_stream_acceptor(
    handle h,
    capy::execution_context& ctx,
    corosio::local_endpoint ep,
    int backlog)
    : local_stream_acceptor(std::move(h), ctx)
{
    open_listener_or_throw(*this, ep, backlog);
}

std::error_code
local_stream_acceptor::open() noexcept
{
    if (is_open())
        return {};
    auto& svc =
        static_cast<detail::local_stream_acceptor_service&>(h_.service());
    auto ec = svc.open_acceptor_socket(
        static_cast<local_stream_acceptor::implementation&>(*h_.get()), AF_UNIX,
        SOCK_STREAM, 0);
    return ec;
}

std::error_code
local_stream_acceptor::assign(native_handle_type fd) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
    auto& svc =
        static_cast<detail::local_stream_acceptor_service&>(h_.service());
    auto ec = svc.assign_socket(
        static_cast<local_stream_acceptor::implementation&>(*h_.get()), fd);
    return ec;
}

native_handle_type
local_stream_acceptor::native_handle() const noexcept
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
local_stream_acceptor::bind(
    corosio::local_endpoint ep, bind_option opt) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);

    if (opt == bind_option::unlink_existing && !ep.empty() && !ep.is_abstract())
    {
        // Only a socket file is removed; anything else at the path is
        // left for bind to report as in use.
        auto p = ep.path();
        char buf[local_endpoint::max_path_length + 1];
        std::memcpy(buf, p.data(), p.size());
        buf[p.size()] = '\0';
#if BOOST_COROSIO_POSIX
        struct stat st;
        if (::lstat(buf, &st) == 0 && S_ISSOCK(st.st_mode))
            ::unlink(buf);
#else
        WIN32_FIND_DATAA fd;
        HANDLE h = ::FindFirstFileA(buf, &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            ::FindClose(h);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                fd.dwReserved0 == af_unix_reparse_tag)
                ::DeleteFileA(buf);
        }
#endif
    }

    auto& svc =
        static_cast<detail::local_stream_acceptor_service&>(h_.service());
    return svc.bind_acceptor(
        static_cast<local_stream_acceptor::implementation&>(*h_.get()), ep);
}

std::error_code
local_stream_acceptor::listen(int backlog) noexcept
{
    if (!is_open())
        return make_error_code(std::errc::bad_file_descriptor);
    auto& svc =
        static_cast<detail::local_stream_acceptor_service&>(h_.service());
    return svc.listen_acceptor(
        static_cast<local_stream_acceptor::implementation&>(*h_.get()),
        backlog);
}

void
local_stream_acceptor::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

capy::results<native_handle_type>
local_stream_acceptor::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return {std::error_code{}, get().release_socket()};
}

void
local_stream_acceptor::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

local_endpoint
local_stream_acceptor::local_endpoint() const noexcept
{
    if (!is_open())
        return corosio::local_endpoint{};
    return get().local_endpoint();
}

capy::results<local_stream_socket>
local_stream_acceptor::take_peer(
    local_stream_acceptor& acc,
    std::error_code ec,
    io_object::implementation*& impl) noexcept
{
    if (ec || !impl)
        return {ec, local_stream_socket()};

    return {
        ec,
        local_stream_socket(handle(
            acc.ctx_,
            detail::use_backend_service<
                detail::local_stream_service_of, detail::local_stream_service>(
                acc.ctx_),
            std::exchange(impl, nullptr)))};
}

void
local_stream_acceptor::discard_peer(
    local_stream_acceptor& acc, io_object::implementation* impl) noexcept
{
    // Its own handle closes and releases the peer, as the socket the
    // awaiter would have received does.
    handle h(
        acc.ctx_,
        detail::use_backend_service<
            detail::local_stream_service_of,
            detail::local_stream_service>(acc.ctx_),
        impl);
}

} // namespace boost::corosio
