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

#ifndef BOOST_COROSIO_TCP_SOCKET_HPP
#define BOOST_COROSIO_TCP_SOCKET_HPP

#include <boost/corosio/family.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/io/io_stream.hpp>
#include <boost/capy/results.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/concept/executor.hpp>

#include <system_error>

#include <concepts>
#include <boost/capy/ex/coro_chain.hpp>

#include <coroutine>
#include <cstddef>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace boost::corosio {

/** Connects, reads, and writes over TCP, from a coroutine.

    This class provides asynchronous TCP socket operations that return
    awaitable types. Each operation participates in the affine awaitable
    protocol. It resumes the awaiting coroutine through that coroutine's
    executor, not through the executor of the context that owns the socket.

    The socket must be opened before performing I/O operations. Operations
    support cancellation through `std::stop_token` via the affine protocol,
    or explicitly through the `cancel()` member function.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. One read, one write, one connect and one
    wait of each direction may be in flight at once. Another of the same
    kind, started before the first's caller resumed, completes
    immediately with `std::errc::operation_in_progress` and leaves the
    first undisturbed.

    @par Semantics
    Wraps the platform TCP/IP stack. Operations dispatch to
    OS socket APIs via the `io_context` reactor (epoll, IOCP,
    kqueue). Satisfies @ref capy::Stream.

    @par Example
    @par !example connect_and_read
*/
class BOOST_COROSIO_DECL tcp_socket : public io_stream
{
public:
    /// The endpoint type used by this socket.
    using endpoint_type = corosio::endpoint;

    /// The shutdown direction type used by this socket.
    using shutdown_type = corosio::shutdown_type;
    using enum corosio::shutdown_type;

    /** Define backend hooks for TCP socket operations.

        Platform backends (epoll, IOCP, kqueue, select) derive from
        this to implement socket I/O, connection, and option management.
    */
    struct implementation : io_stream::implementation
    {
        /** Initiate an asynchronous connect to the given endpoint.

            @param cont Continuation to resume on completion; it lives in
                the awaiting frame until then.
            @param ex Executor for dispatching the completion.
            @param ep The remote endpoint to connect to.
            @param token Stop token for cancellation.
            @param ec Output error code.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> connect(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            endpoint ep,
            std::stop_token token,
            std::error_code* ec) = 0;

        /** Initiate an asynchronous wait for socket readiness.

            Completes when the socket becomes ready for the
            specified direction, or an error condition is
            reported. No bytes are transferred.

            @param cont Coroutine chain to resume on completion.
            @param ex Executor for dispatching the completion.
            @param w The direction to wait on.
            @param token Stop token for cancellation.
            @param ec Output error code.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> wait(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            wait_type w,
            std::stop_token token,
            std::error_code* ec) = 0;

        /** Shut down the socket for the given direction(s).

            @param what The shutdown direction.

            @return Error code on failure, empty on success.
        */
        virtual std::error_code shutdown(shutdown_type what) noexcept = 0;

        /// Return the platform socket descriptor.
        virtual native_handle_type native_handle() const noexcept = 0;

        /** Return the socket's address family.

            Socket options render for this family.

            @return The socket's address family.
        */
        virtual corosio::family family() const noexcept = 0;

        /** Release ownership of the native socket handle.

            Deregisters the socket from the backend and cancels
            pending operations without closing the descriptor. The
            caller takes ownership.

            @return The native handle.
        */
        virtual native_handle_type release_socket() noexcept = 0;

        /** Request cancellation of pending asynchronous operations.

            Operations still in flight complete with `operation_canceled`; an
            operation whose result is already decided reports that result.
            Check `ec == cond::canceled` for portable comparison.
        */
        virtual void cancel() noexcept = 0;

        /** Set a socket option.

            @param level The protocol level (e.g. `SOL_SOCKET`).
            @param optname The option name (e.g. `SO_KEEPALIVE`).
            @param data Pointer to the option value.
            @param size Size of the option value in bytes.
            @return Error code on failure, empty on success.
        */
        virtual std::error_code set_option(
            int level,
            int optname,
            void const* data,
            std::size_t size) noexcept = 0;

        /** Get a socket option.

            @param level The protocol level (e.g. `SOL_SOCKET`).
            @param optname The option name (e.g. `SO_KEEPALIVE`).
            @param data Pointer to receive the option value.
            @param size On entry, the size of the buffer. On exit,
                the size of the option value.
            @return Error code on failure, empty on success.
        */
        virtual std::error_code
        get_option(int level, int optname, void* data, std::size_t* size)
            const noexcept = 0;

        /// Return the cached local endpoint.
        virtual endpoint local_endpoint() const noexcept = 0;

        /// Return the cached remote endpoint.
        virtual endpoint remote_endpoint() const noexcept = 0;
    };

    /// Represent the awaitable returned by @ref connect.
    struct connect_awaitable : detail::void_op_base<connect_awaitable>
    {
    private:
        friend tcp_socket;

        connect_awaitable(tcp_socket& s, endpoint ep) noexcept
            : s_(s)
            , endpoint_(ep)
        {
        }

        friend detail::void_op_base<connect_awaitable>;

        tcp_socket& s_;
        endpoint endpoint_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::op_connect);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().connect(
                std::move(cont), ex, endpoint_, token, &ec_);
        }
    };

    /// Represent the awaitable returned by @ref wait.
    struct wait_awaitable : detail::void_op_base<wait_awaitable>
    {
    private:
        friend tcp_socket;

        wait_awaitable(tcp_socket& s, wait_type w) noexcept : s_(s), w_(w) {}

        friend detail::void_op_base<wait_awaitable>;

        tcp_socket& s_;
        wait_type w_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::wait_kind(w_));
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().wait(std::move(cont), ex, w_, token, &ec_);
        }
    };

public:
    /** Closes the socket if open, cancelling any pending operations. */
    ~tcp_socket() override;

    /** Construct a socket from an execution context.

        @param ctx The execution context that owns this socket.
    */
    explicit tcp_socket(capy::execution_context& ctx);

    /** Construct a socket from an executor.

        The socket is associated with the executor's context.

        @tparam Ex A type satisfying capy::Executor.

        @param ex The executor whose context owns the socket.
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, tcp_socket>) &&
        capy::Executor<Ex>
    explicit tcp_socket(Ex const& ex) : tcp_socket(ex.context())
    {
    }

    /** Move constructor.

        Transfers ownership of the socket resources.

        @param other The socket to move from.

        @pre No awaitables returned by @p other's methods exist.
        @pre @p other is not referenced as a peer in any outstanding
            accept awaitable.
        @pre The execution context associated with @p other must
            outlive this socket.
    */
    tcp_socket(tcp_socket&& other) noexcept : io_object(std::move(other)) {}

    /** Move assignment operator.

        Closes any existing socket and transfers ownership.

        @param other The socket to move from.

        @pre No awaitables returned by either `*this` or @p other's
            methods exist.
        @pre Neither `*this` nor @p other is referenced as a peer in
            any outstanding accept awaitable.
        @pre The execution context associated with @p other must
            outlive this socket.

        @return Reference to this socket.
    */
    tcp_socket& operator=(tcp_socket&& other) noexcept
    {
        if (this != &other)
        {
            close();
            h_ = std::move(other.h_);
        }
        return *this;
    }

    /// Copy construction is disabled; the handle is uniquely owned.
    tcp_socket(tcp_socket const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    tcp_socket& operator=(tcp_socket const&) = delete;

    /** Open the socket.

        Creates a TCP socket and associates it with the platform
        reactor (IOCP on Windows). Calling @ref connect on a closed
        socket opens it automatically with the endpoint's address family.
        An explicit `open()` is therefore needed only when socket options
        must be set before connecting.

        Failures such as descriptor exhaustion are normal runtime
        conditions and are reported through the returned error code.
        Opening an already-open socket is a no-op that reports
        success.

        @param f The address family (IPv4 or IPv6). Defaults to
            `family::v4`.

        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code open(family f = family::v4) noexcept;

    /** Bind the socket to a local endpoint.

        Associates the socket with a local address and port before
        connecting. Useful for multi-homed hosts or source-port
        pinning.

        @param ep The local endpoint to bind to.

        @return An error code indicating success or the reason for
            failure.

        @par Error Conditions
        @li `errc::address_in_use`: The endpoint is already in use.
        @li `errc::address_not_available`: The address is not
            available on any local interface.
        @li `errc::permission_denied`: Insufficient privileges to
            bind to the endpoint (e.g., privileged port).
        @li `errc::bad_file_descriptor`: The socket is closed.
    */
    [[nodiscard]] std::error_code bind(endpoint ep) noexcept;

    /** Close the socket.

        Releases socket resources. Any pending operations complete
        with `errc::operation_canceled`.
    */
    void close() noexcept;

    /** Check if the socket is open.

        @return `true` if the socket is open and ready for operations.
    */
    bool is_open() const noexcept
    {
#if BOOST_COROSIO_HAS_IOCP && !defined(BOOST_COROSIO_MRDOCS)
        return h_ && get().native_handle() != ~native_handle_type(0);
#else
        return h_ && get().native_handle() >= 0;
#endif
    }

    /** Initiate an asynchronous connect operation.

        If the socket is not already open, it is opened automatically
        using the address family of @p ep (IPv4 or IPv6). If the socket
        is already open, the existing file descriptor is used as-is.

        The operation supports cancellation via `std::stop_token` through
        the affine awaitable protocol. If the associated stop token is
        triggered, the operation completes immediately with
        `errc::operation_canceled`.

        @param ep The remote endpoint to connect to.

        @return An awaitable that completes with `results<>`.
            Returns success (default `error_code`) on successful connection,
            or an error code on failure including:
            - `connection_refused`: No server listening at endpoint
            - `timed_out`: Connection attempt timed out
            - `network_unreachable`: No route to host
            - `operation_canceled`: Cancelled via stop_token or cancel().
                Check `ec == cond::canceled` for portable comparison.

        If the socket needs to be opened and the open fails, the
        awaitable completes immediately with that error.

        @pre This socket must outlive the returned awaitable.

        @par Example
        @par !example connect
    */
    [[nodiscard]] auto connect(endpoint ep)
    {
        connect_awaitable aw(*this, ep);
        if (!is_open())
            aw.ec_ = open(ep.address().family());
        return aw;
    }

    /** Wait for the socket to become ready in a given direction.

        Suspends until the socket is ready for the requested
        direction, or an error condition is reported. No bytes are
        transferred. This suits C libraries that own the I/O on a
        nonblocking fd and need only readiness notification, such as
        libpq async and libssh.

        The operation supports cancellation via `std::stop_token`
        through the affine awaitable protocol. If the associated
        stop token is triggered, the operation completes
        immediately with `errc::operation_canceled`.

        @par Thread Safety
        A read wait, a write wait and an error wait may be pending at
        once, one of each direction. Another wait of a direction
        already pending completes immediately with
        `std::errc::operation_in_progress`.

        @param w The wait direction (read, write, or error).

        @return An awaitable that completes with `results<>`.
            On success, the wait consumes no bytes from the
            stream; a subsequent `read_some` (for read waits)
            returns the available data.

        A closed socket completes with `errc::bad_file_descriptor`.

        @pre This socket must outlive the returned awaitable.
    */
    [[nodiscard]] auto wait(wait_type w)
    {
        return wait_awaitable(*this, w);
    }

    /** Cancel any pending asynchronous operations.

        Operations still in flight complete with `errc::operation_canceled`;
        an operation whose result is already decided reports that result.
        Check `ec == cond::canceled` for portable comparison.
    */
    void cancel() noexcept;

    /** Get the native socket handle.

        Returns the underlying platform-specific socket descriptor.
        On POSIX systems this is an `int` file descriptor.
        On Windows this is a `SOCKET` handle.

        @return The native socket handle, or -1/INVALID_SOCKET if not open.

        @pre None. May be called on closed sockets.
    */
    native_handle_type native_handle() const noexcept;

    /** Assign an existing native socket to this object.

        Adopts a TCP socket created outside the library — received
        from another process, inherited, or made natively — and
        registers it with the backend. The socket must be a stream
        socket in the `AF_INET` or `AF_INET6` family. On POSIX, adoption
        sets `O_NONBLOCK` on the descriptor once it passes validation,
        and the flag stays set after `release()`. Nothing else is
        altered, and an fd that fails validation is left untouched. On
        Windows the socket must be overlapped-capable.
        Its `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode is left as it
        is, and a socket already in the mode is accepted.

        The object must be closed. To replace a held socket, `close()`
        or `release()` it first.

        @par Exception Safety
        Throws nothing. On failure the object is unchanged and the
        caller retains ownership of `fd`.

        @param fd The native socket to adopt. On success the object
            owns it and closes it.

        @return `error::already_open` if this object is open.
            Otherwise the error code, empty on success. Validation and
            registration failures are normal runtime conditions when
            adopting foreign descriptors.
    */
    [[nodiscard]] std::error_code assign(native_handle_type fd) noexcept;

    /** Release ownership of the native socket handle.

        Deregisters the socket from the backend and cancels pending
        operations without closing the descriptor. The caller takes
        ownership of the returned handle.

        A closed object reports `errc::bad_file_descriptor` and the
        returned handle is the invalid sentinel ( -1, or
        `INVALID_SOCKET` on Windows ), never zero.

        @note With the IOCP backend, a socket released while operations
        on it are in flight stays bound to this context's completion
        port for good. Windows refuses to unbind a handle with I/O
        outstanding, so no context, this one included, can assign it
        afterwards. Its cancelled operations still complete normally.

        @note With the IOCP backend, detaching the socket from the
        completion port also takes it out of
        `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode. Before Windows 8.1
        it cannot be detached and keeps the mode; see
        @ref skip_on_success_mode.

        @return The error code and the native handle.

        @post is_open() == false
    */
    [[nodiscard]] capy::results<native_handle_type> release() noexcept;

    /** Disable sends or receives on the socket.

        TCP connections are full-duplex: each direction (send and receive)
        operates independently. This function allows you to close one or
        both directions without destroying the socket.

        @li @ref shutdown_send sends a TCP FIN packet to the peer,
            signaling that you have no more data to send. You can still
            receive data until the peer also closes their send direction.
            This is the most common use case, typically called before
            close() to ensure graceful connection termination.

        @li @ref shutdown_receive disables reading on the socket. This
            does not send anything to the peer. The peer is not informed
            and may continue sending data. Subsequent reads fail
            or return end-of-file. Incoming data may be discarded or
            buffered depending on the operating system.

        @li @ref shutdown_both combines both effects: sends a FIN and
            disables reading.

        When the peer shuts down their send direction (sends a FIN),
        subsequent read operations complete with `capy::cond::eof`.
        Use the portable condition test rather than comparing error
        codes directly:

        @par !example shutdown

        @par Error Conditions
        Failures such as a peer that already disconnected are
        normal runtime conditions and are reported through the
        returned error code. A closed socket reports
        `errc::bad_file_descriptor`.

        @param what Determines which operations are no longer allowed.

        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code shutdown(shutdown_type what) noexcept;

    /** Set a socket option.

        Applies a type-safe socket option to the underlying socket.
        The option type encodes the protocol level and option name.

        Fails with `errc::bad_file_descriptor` if the socket is not
        open, or with the error the operating system reports.

        @par Example
        @par !example set_option

        @param opt The option to set.

        @return The error code, empty on success.
    */
    template<class Option>
    [[nodiscard]] std::error_code set_option(Option const& opt) noexcept
    {
        if (!is_open())
            return make_error_code(std::errc::bad_file_descriptor);
        auto const fam = get().family();
        return get().set_option(
            opt.level(fam), opt.name(fam), opt.data(fam), opt.size(fam));
    }

    /** Get a socket option.

        Retrieves the current value of a type-safe socket option.

        Fails with `errc::bad_file_descriptor` if the socket is not
        open, or with the error the operating system reports. On
        failure the option is value-initialized.

        @par Example
        @par !example get_option

        @return The error code and the option value.
    */
    template<class Option>
    [[nodiscard]] capy::results<Option> get_option() const noexcept
    {
        if (!is_open())
            return {make_error_code(std::errc::bad_file_descriptor), Option{}};
        Option opt{};
        auto const fam = get().family();
        std::size_t sz = opt.size(fam);
        if (auto ec = get().get_option(
                opt.level(fam), opt.name(fam), opt.data(fam), &sz))
            return {ec, Option{}};
        opt.resize(fam, sz);
        return {std::error_code{}, std::move(opt)};
    }

    /** Get the local endpoint of the socket.

        Returns the local address and port to which the socket is bound.
        For a connected socket, this is the local side of the connection.
        The endpoint is cached when the connection is established.

        @return The local endpoint, or a default endpoint (0.0.0.0:0) if
            the socket is not connected.

        @par Thread Safety
        The cached endpoint value is set during connect/accept completion
        and cleared during close(). This function may be called concurrently
        with I/O operations, but must not be called concurrently with
        connect(), accept(), or close().
    */
    endpoint local_endpoint() const noexcept;

    /** Get the remote endpoint of the socket.

        Returns the remote address and port to which the socket is connected.
        The endpoint is cached when the connection is established.

        @return The remote endpoint, or a default endpoint (0.0.0.0:0) if
            the socket is not connected.

        @par Thread Safety
        The cached endpoint value is set during connect/accept completion
        and cleared during close(). This function may be called concurrently
        with I/O operations, but must not be called concurrently with
        connect(), accept(), or close().
    */
    endpoint remote_endpoint() const noexcept;

protected:
    /// Default construct a closed socket for a derived class to open.
    tcp_socket() noexcept = default;

    /** Adopt an existing handle.

        @param h The handle the socket takes ownership of.
    */
    explicit tcp_socket(handle h) noexcept : io_object(std::move(h)) {}

private:
    friend class tcp_acceptor;

    /// Open the socket for the given protocol triple.
    [[nodiscard]] std::error_code
    open_for_family(int family, int type, int protocol) noexcept;

    inline implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

} // namespace boost::corosio

#endif
