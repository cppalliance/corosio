//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_NATIVE_SOCKET_BASE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_NATIVE_SOCKET_BASE_HPP

#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/native/detail/make_err.hpp>

#include <atomic>
#include <memory>
#include <system_error>
#include <utility>

#include <errno.h>
#include <sys/socket.h>

/*
    Readiness/completion-agnostic socket base for the POSIX-fd backends.

    Holds the part of a socket impl that does not care whether the backend
    is readiness-based (epoll/kqueue/select, which park ops on a
    descriptor_state) or completion-based (io_uring, which submits SQEs):
    the file descriptor, the cached family and local endpoint, and the
    synchronous accessors (native_handle / options / bind). The impl
    lifecycle (the intrusive refcount + the owning service's recycling
    pool) is carried by `io_object::implementation`, not by this base.

    reactor_basic_socket derives from this and adds the readiness machinery
    (descriptor_state, register_op, the cancel/close that deregister from
    the reactor). io_uring's socket impls derive from it and add their op
    slots + SQE submission. This is the socket-layer analogue of io_uring
    deriving from reactor_scheduler: io_uring sockets share the reactor's
    readiness-agnostic socket surface, while the on-EAGAIN action (park vs
    submit-SQE) and the op model stay backend-specific.

    @tparam Derived   The concrete socket type (CRTP).
    @tparam ImplBase  The public vtable base (tcp_socket::implementation,
                      udp_socket::implementation, ...).
    @tparam Endpoint  The endpoint type (endpoint or local_endpoint).
*/

namespace boost::corosio::detail {

/** Resolution state of a socket's cached endpoint.

    @li `unresolved`: never set; the accessor returns the default
        endpoint (open-but-unbound socket, failed connect).
    @li `lazy_pending`: the socket has an authoritative endpoint that
        has not been fetched; the accessor resolves it via
        `getsockname` or `getpeername` on first read.
    @li `resolving`: one thread is populating the cached endpoint;
        concurrent readers wait for `resolved`.
    @li `resolved`: resolution has completed and will not be retried
        (retaining any pre-seeded fallback if the query failed).
*/
enum class socket_endpoint_state : int
{
    unresolved,
    lazy_pending,
    resolving,
    resolved
};

template<class Endpoint, class QueryFn>
Endpoint
resolve_lazy_endpoint(
    std::atomic<socket_endpoint_state>& state,
    Endpoint& cached,
    int fd,
    QueryFn query) noexcept
{
    auto expected = socket_endpoint_state::lazy_pending;
    if (state.compare_exchange_strong(
            expected, socket_endpoint_state::resolving,
            std::memory_order_acq_rel, std::memory_order_acquire))
    {
        if (fd >= 0)
        {
            sockaddr_storage storage{};
            socklen_t len = sizeof(storage);
            if (query(fd, reinterpret_cast<sockaddr*>(&storage), &len) == 0)
                cached = from_sockaddr_as(storage, len, Endpoint{});
        }
        state.store(socket_endpoint_state::resolved, std::memory_order_release);
        state.notify_all();
        return cached;
    }
    while (expected == socket_endpoint_state::resolving)
    {
        state.wait(socket_endpoint_state::resolving, std::memory_order_acquire);
        expected = state.load(std::memory_order_acquire);
    }
    return cached;
}

template<class Derived, class ImplBase, class Endpoint = endpoint>
class native_socket_base
    : public ImplBase
{
protected:
    // CRTP base: not publicly constructible. The check's preferred fix
    // (private ctor + `friend Derived`) is infeasible here — the reactor
    // sockets reach this base through intermediate templates
    // (reactor_stream_socket -> reactor_basic_socket) that are not `Derived`,
    // so a private ctor would stop those intermediates from constructing it.
    // Protected is the correct access; suppress the private-only suggestion.
    // NOLINTNEXTLINE(bugprone-crtp-constructor-accessibility)
    native_socket_base() = default;

    int fd_ = -1;
    // Option calls, connects and datagram sends all need the family.
    // Backends seed it where they know it and clear it whenever the
    // descriptor goes; otherwise it is looked up once, on first use.
    mutable int family_ = AF_UNSPEC;
    mutable std::atomic<socket_endpoint_state> local_endpoint_state_{
        socket_endpoint_state::unresolved};
    mutable Endpoint local_endpoint_;

public:
    ~native_socket_base() override = default;

    /// Return the underlying file descriptor.
    native_handle_type native_handle() const noexcept override
    {
        return fd_;
    }

    /// Return the socket's address family.
    corosio::family family() const noexcept override
    {
        return to_family(native_family());
    }

    /** Return the descriptor's native address family.

        @return `AF_INET`, `AF_INET6`, `AF_UNIX`, or `AF_UNSPEC` if the
            socket is closed or the lookup fails.
    */
    int native_family() const noexcept
    {
        if (fd_ < 0)
            return AF_UNSPEC;
        // A failed lookup stays uncached, so the next call retries.
        if (family_ == AF_UNSPEC)
            family_ = socket_family(fd_);
        return family_;
    }

    /// Return the cached local endpoint, resolving lazily on first read.
    Endpoint local_endpoint() const noexcept override
    {
        auto const st = local_endpoint_state_.load(std::memory_order_acquire);
        if (st == socket_endpoint_state::resolved ||
            st == socket_endpoint_state::unresolved)
            return local_endpoint_;
        return resolve_lazy_endpoint(
            local_endpoint_state_, local_endpoint_, fd_, &::getsockname);
    }

    /// Return true if the socket has an open file descriptor.
    bool is_open() const noexcept
    {
        return fd_ >= 0;
    }

    /// Set a socket option.
    std::error_code set_option(
        int level,
        int optname,
        void const* data,
        std::size_t size) noexcept override
    {
        if (::setsockopt(
                fd_, level, optname, data, static_cast<socklen_t>(size)) != 0)
            return make_err(errno);
        return {};
    }

    /// Get a socket option.
    std::error_code
    get_option(int level, int optname, void* data, std::size_t* size)
        const noexcept override
    {
        socklen_t len = static_cast<socklen_t>(*size);
        if (::getsockopt(fd_, level, optname, data, &len) != 0)
            return make_err(errno);
        *size = static_cast<std::size_t>(len);
        return {};
    }

    /// Assign the file descriptor and, when known, its family.
    void set_socket(int fd, int family = AF_UNSPEC) noexcept
    {
        fd_     = fd;
        family_ = family;
    }

    /// Cache an authoritative local endpoint.
    void set_local_endpoint(Endpoint ep) noexcept
    {
        local_endpoint_ = std::move(ep);
        local_endpoint_state_.store(
            socket_endpoint_state::resolved, std::memory_order_release);
    }

    /// Mark the local endpoint for lazy resolution on first read.
    void mark_local_endpoint_lazy(Endpoint fallback = Endpoint{}) noexcept
    {
        local_endpoint_ = std::move(fallback);
        local_endpoint_state_.store(
            socket_endpoint_state::lazy_pending, std::memory_order_release);
    }

    /// Clear the cached local endpoint to unresolved.
    void reset_local_endpoint() noexcept
    {
        local_endpoint_ = Endpoint{};
        local_endpoint_state_.store(
            socket_endpoint_state::unresolved, std::memory_order_release);
    }

    /** Bind the socket to a local endpoint.

        Calls ::bind() and caches the resulting local endpoint via
        getsockname(). Readiness-agnostic; usable by any fd backend.

        @param ep The endpoint to bind to.
        @return Error code on failure, empty on success.
    */
    std::error_code do_bind(Endpoint const& ep) noexcept
    {
        sockaddr_storage storage{};
        socklen_t addrlen = to_sockaddr(ep, native_family(), storage);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&storage), addrlen) != 0)
            return make_err(errno);

        sockaddr_storage local_storage{};
        socklen_t local_len = sizeof(local_storage);
        if (::getsockname(
                fd_, reinterpret_cast<sockaddr*>(&local_storage), &local_len) ==
            0)
            set_local_endpoint(
                from_sockaddr_as(local_storage, local_len, Endpoint{}));

        return {};
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_NATIVE_SOCKET_BASE_HPP
