//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_LOCAL_STREAM_SOCKET_HPP
#define BOOST_COROSIO_LOCAL_STREAM_SOCKET_HPP

#include <boost/corosio/family.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/io/io_stream.hpp>
#include <boost/capy/results.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/local_endpoint.hpp>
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

/** Reads and writes a Unix domain stream, from a coroutine.

    This class provides asynchronous Unix domain stream socket
    operations that return awaitable types. Each operation
    participates in the affine awaitable protocol. It resumes the
    awaiting coroutine through that coroutine's executor, not through
    the executor of the context that owns the socket.

    The socket must be opened before performing I/O operations.
    Operations support cancellation through `std::stop_token` via
    the affine protocol, or explicitly through the `cancel()`
    member function.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. One read, one write, one connect and one
    wait of each direction may be in flight at once. Another of the same
    kind, started before the first's caller resumed, completes
    immediately with `std::errc::operation_in_progress` and leaves the
    first undisturbed.

    @par Semantics
    Wraps the platform Unix domain socket stack. Operations
    dispatch to OS socket APIs via the `io_context` backend
    (epoll, kqueue, select, or IOCP). Satisfies @ref capy::Stream.

    @par Example
    @par !example connect_and_read
*/
class BOOST_COROSIO_DECL local_stream_socket : public io_stream
{
public:
    /// The endpoint type used by this socket.
    using endpoint_type = corosio::local_endpoint;

    /// The shutdown direction type used by this socket.
    using shutdown_type = corosio::shutdown_type;
    using enum corosio::shutdown_type;

    /** Define backend hooks for local stream socket operations.

        Platform backends (epoll, kqueue, select) derive from this
        to implement socket I/O, connection, and option management.
    */
    struct implementation : io_stream::implementation
    {
        /** Initiate an asynchronous connect to the given endpoint.

            @param cont Continuation to resume on completion; it lives in
                the awaiting frame until then.
            @param ex Executor for dispatching the completion.
            @param ep The local endpoint (path) to connect to.
            @param token Stop token for cancellation.
            @param ec Output error code.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> connect(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            corosio::local_endpoint ep,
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

            Local sockets have no IP family; implementations return
            `v4`, which the family-neutral options applicable to them
            ignore.

            @return The address family for option rendering.
        */
        virtual corosio::family family() const noexcept = 0;

        /** Release ownership of the native socket handle.

            Deregisters the socket from the reactor without closing
            the descriptor. The caller takes ownership.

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
        virtual corosio::local_endpoint local_endpoint() const noexcept = 0;

        /// Return the cached remote endpoint.
        virtual corosio::local_endpoint remote_endpoint() const noexcept = 0;
    };

    /// Represent the awaitable returned by @ref connect.
    struct connect_awaitable : detail::void_op_base<connect_awaitable>
    {
    private:
        friend local_stream_socket;

        connect_awaitable(
            local_stream_socket& s, corosio::local_endpoint ep) noexcept
            : s_(s)
            , endpoint_(ep)
        {
        }

        friend detail::void_op_base<connect_awaitable>;

        local_stream_socket& s_;
        corosio::local_endpoint endpoint_;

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
        friend local_stream_socket;

        wait_awaitable(local_stream_socket& s, wait_type w) noexcept
            : s_(s)
            , w_(w)
        {
        }

        friend detail::void_op_base<wait_awaitable>;

        local_stream_socket& s_;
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
    /** Destructor.

        Closes the socket if open, cancelling any pending operations.
    */
    ~local_stream_socket() override;

    /** Construct a socket from an execution context.

        @param ctx The execution context that owns this socket.
    */
    explicit local_stream_socket(capy::execution_context& ctx);

    /** Construct a socket from an executor.

        The socket is associated with the executor's context.

        @tparam Ex A type satisfying capy::Executor.

        @param ex The executor whose context owns the socket.
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, local_stream_socket>) &&
        capy::Executor<Ex>
    explicit local_stream_socket(Ex const& ex)
        : local_stream_socket(ex.context())
    {
    }

    /** Move constructor.

        Transfers ownership of the socket resources.

        @param other The socket to move from.

        @pre No awaitables returned by @p other's methods exist.
        @pre The execution context associated with @p other must
            outlive this socket.
    */
    local_stream_socket(local_stream_socket&& other) noexcept
        : io_object(std::move(other))
    {
    }

    /** Move assignment operator.

        Closes any existing socket and transfers ownership.

        @param other The socket to move from.

        @pre No awaitables returned by either `*this` or @p other's
            methods exist.
        @pre The execution context associated with @p other must
            outlive this socket.

        @return Reference to this socket.
    */
    local_stream_socket& operator=(local_stream_socket&& other) noexcept
    {
        if (this != &other)
        {
            close();
            io_object::operator=(std::move(other));
        }
        return *this;
    }

    /// Copy construction is disabled; the handle is uniquely owned.
    local_stream_socket(local_stream_socket const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    local_stream_socket& operator=(local_stream_socket const&) = delete;

    /** Open the socket.

        Creates a Unix stream socket and associates it with
        the platform reactor.

        Failures such as descriptor exhaustion are normal runtime
        conditions and are reported through the returned error code.
        Opening an already-open socket is a no-op that reports
        success.


        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code open() noexcept;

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

        If the socket is not already open, it is opened automatically.

        @param ep The local endpoint (path) to connect to.

        @return An awaitable that completes with `results<>`.

        If the socket needs to be opened and the open fails, the
        awaitable completes immediately with that error.
    */
    [[nodiscard]] auto connect(corosio::local_endpoint ep)
    {
        connect_awaitable aw(*this, ep);
        if (!is_open())
            aw.ec_ = open();
        return aw;
    }

    /** Wait for the socket to become ready in a given direction.

        Suspends until the socket is ready for the requested
        direction, or an error condition is reported. No bytes
        are transferred.

        @par Thread Safety
        A read wait, a write wait and an error wait may be pending at
        once, one of each direction. Another wait of a direction
        already pending completes immediately with
        `std::errc::operation_in_progress`.

        @param w The wait direction (read, write, or error).

        @return An awaitable that completes with `results<>`.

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

        @return The native socket handle, or an invalid sentinel
            if not open.
    */
    native_handle_type native_handle() const noexcept;

    /** Query the number of bytes available for reading.

        A closed socket reports `errc::bad_file_descriptor`. Other
        failures carry the error code from the operating system. On
        failure the count is zero.

        @return The error code and the number of readable bytes.
    */
    [[nodiscard]] capy::results<std::size_t> available() const noexcept;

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

        Unix stream connections are full-duplex: each direction
        (send and receive) operates independently. This function
        allows you to close one or both directions without
        destroying the socket.

        Failures such as a peer that already disconnected are
        normal runtime conditions and are reported through the
        returned error code. A closed socket reports
        `errc::bad_file_descriptor`.

        @param what Determines which operations are no longer
            allowed.

        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code shutdown(shutdown_type what) noexcept;

    /** Set a socket option.

        Applies a type-safe socket option to the underlying socket.
        The option type encodes the protocol level and option name.

        Fails with `errc::bad_file_descriptor` if the socket is not
        open, or with the error the operating system reports.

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

    /** Assign an existing native socket to this object.

        Adopts a Unix domain stream socket created outside the
        library — from `socketpair()`, received over `SCM_RIGHTS`,
        or made natively — and registers it with the backend. The
        socket must be a stream socket in the `AF_UNIX` family.
        On POSIX, adoption sets `O_NONBLOCK` on the descriptor once it
        passes validation, and the flag stays set after `release()`.
        Nothing else is altered, and an fd that fails validation is left
        untouched. On Windows the socket must be overlapped-capable.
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

    /** Get the local endpoint of the socket.

        Returns the local address (path) to which the socket is bound.
        The endpoint is cached when the connection is established.

        @return The local endpoint, or a default endpoint if the socket
            is not connected.
    */
    corosio::local_endpoint local_endpoint() const noexcept;

    /** Get the remote endpoint of the socket.

        Returns the remote address (path) to which the socket is connected.
        The endpoint is cached when the connection is established.

        @return The remote endpoint, or a default endpoint if the socket
            is not connected.
    */
    corosio::local_endpoint remote_endpoint() const noexcept;

protected:
    /// Default construct a closed socket for a derived class to open.
    local_stream_socket() noexcept = default;

    /** Adopt an existing handle.

        @param h The handle the socket takes ownership of.
    */
    explicit local_stream_socket(handle h) noexcept : io_object(std::move(h)) {}

private:
    friend class local_stream_acceptor;

    [[nodiscard]] std::error_code
    open_for_family(int family, int type, int protocol) noexcept;

    inline implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_LOCAL_STREAM_SOCKET_HPP
