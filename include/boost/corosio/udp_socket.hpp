//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_UDP_SOCKET_HPP
#define BOOST_COROSIO_UDP_SOCKET_HPP

#include <boost/corosio/family.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/capy/results.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/message_flags.hpp>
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

/** Sends and receives datagrams over UDP, from a coroutine.

    This class provides asynchronous UDP datagram operations that
    return awaitable types. Each operation participates in the affine
    awaitable protocol. It resumes the awaiting coroutine through that
    coroutine's executor, not through the executor of the context that
    owns the socket.

    Supports two modes of operation:

    **Connectionless mode**: each `send_to` specifies a destination
    endpoint, and each `recv_from` captures the source endpoint.
    The socket must be opened (and optionally bound) before I/O.

    **Connected mode**: call `connect()` to set a default peer,
    then use `send()`/`recv()` without endpoint arguments.
    The kernel filters incoming datagrams to those from the
    connected peer.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. One receive (`recv` or `recv_from`), one
    send (`send` or `send_to`), one connect and one wait of each
    direction may be in flight at once. Another of the same kind,
    started before the first's caller resumed, completes immediately
    with `std::errc::operation_in_progress` and leaves the first
    undisturbed.

    @par Example
    @par !example udp_socket
*/
class BOOST_COROSIO_DECL udp_socket : public io_object
{
public:
    /// The shutdown direction type used by this socket.
    using shutdown_type = corosio::shutdown_type;
    using enum corosio::shutdown_type;

    /** Define backend hooks for UDP socket operations.

        Platform backends (epoll, kqueue, select) derive from
        this to implement datagram I/O and option management.
    */
    struct implementation : io_object::implementation
    {
        /** Initiate an asynchronous `send_to` operation.

            @param cont Continuation to resume on completion; it lives in
                the awaiting frame until then.
            @param ex Executor for dispatching the completion.
            @param buf The buffer data to send.
            @param dest The destination endpoint.
            @param flags Portable @ref message_flags bits (for example
                `message_flags::do_not_route`). The backend translates
                these to native `MSG_*` constants.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param bytes_out Output bytes transferred.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> send_to(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            detail::buffer_param buf,
            endpoint dest,
            int flags,
            std::stop_token token,
            std::error_code* ec,
            std::size_t* bytes_out) = 0;

        /** Initiate an asynchronous `recv_from` operation.

            @param cont Coroutine chain to resume on completion.
            @param ex Executor for dispatching the completion.
            @param buf The buffer to receive into.
            @param source Output endpoint for the sender's address.
            @param flags Portable @ref message_flags bits (for example
                `message_flags::peek`). The backend translates these to
                native `MSG_*` constants.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param bytes_out Output bytes transferred.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> recv_from(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            detail::buffer_param buf,
            endpoint* source,
            int flags,
            std::stop_token token,
            std::error_code* ec,
            std::size_t* bytes_out) = 0;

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

            Operations still in flight complete with `operation_canceled`;
            an operation whose result is already decided reports that
            result. Check `ec == cond::canceled` for portable comparison.
        */
        virtual void cancel() noexcept = 0;

        /** Shut down the socket in one or both directions.

            @param what Which directions to disable.

            @return The error code, empty on success.
        */
        virtual std::error_code shutdown(shutdown_type what) noexcept = 0;

        /** Set a socket option.

            @param level The protocol level (e.g. `SOL_SOCKET`).
            @param optname The option name.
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
            @param optname The option name.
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

        /// Return the cached remote endpoint (connected mode).
        virtual endpoint remote_endpoint() const noexcept = 0;

        /** Initiate an asynchronous connect to set the default peer.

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

        /** Initiate an asynchronous connected send operation.

            @param cont Coroutine chain to resume on completion.
            @param ex Executor for dispatching the completion.
            @param buf The buffer data to send.
            @param flags Portable @ref message_flags bits (for example
                `message_flags::do_not_route`). The backend translates
                these to native `MSG_*` constants.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param bytes_out Output bytes transferred.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> send(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            detail::buffer_param buf,
            int flags,
            std::stop_token token,
            std::error_code* ec,
            std::size_t* bytes_out) = 0;

        /** Initiate an asynchronous connected `recv` operation.

            @param cont Coroutine chain to resume on completion.
            @param ex Executor for dispatching the completion.
            @param buf The buffer to receive into.
            @param flags Portable @ref message_flags bits (for example
                `message_flags::peek`). The backend translates these to
                native `MSG_*` constants.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param bytes_out Output bytes transferred.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> recv(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            detail::buffer_param buf,
            int flags,
            std::stop_token token,
            std::error_code* ec,
            std::size_t* bytes_out) = 0;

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
    };

    /** Represent the awaitable returned by @ref send_to.

        Captures the destination endpoint and buffer, then dispatches
        to the backend implementation on suspension.
    */
    struct send_to_awaitable : detail::bytes_op_base<send_to_awaitable>
    {
    private:
        friend udp_socket;

        send_to_awaitable(
            udp_socket& s,
            detail::buffer_param buf,
            endpoint dest,
            int flags = 0) noexcept
            : s_(s)
            , buf_(buf)
            , dest_(dest)
            , flags_(flags)
        {
        }

        friend detail::bytes_op_base<send_to_awaitable>;

        udp_socket& s_;
        detail::buffer_param buf_;
        endpoint dest_;
        int flags_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::op_write);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().send_to(
                std::move(cont), ex, buf_, dest_, flags_, token, &ec_, &bytes_);
        }
    };

    /** Represent the awaitable returned by @ref recv_from.

        Captures the source endpoint reference and buffer, then
        dispatches to the backend implementation on suspension.
    */
    struct recv_from_awaitable : detail::bytes_op_base<recv_from_awaitable>
    {
    private:
        friend udp_socket;

        recv_from_awaitable(
            udp_socket& s,
            detail::buffer_param buf,
            endpoint& source,
            int flags = 0) noexcept
            : s_(s)
            , buf_(buf)
            , source_(source)
            , flags_(flags)
        {
        }

        friend detail::bytes_op_base<recv_from_awaitable>;

        udp_socket& s_;
        detail::buffer_param buf_;
        endpoint& source_;
        int flags_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::op_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().recv_from(
                std::move(cont), ex, buf_, &source_, flags_, token, &ec_,
                &bytes_);
        }
    };

    /// Represent the awaitable returned by @ref connect.
    struct connect_awaitable : detail::void_op_base<connect_awaitable>
    {
    private:
        friend udp_socket;

        connect_awaitable(udp_socket& s, endpoint ep) noexcept
            : s_(s)
            , endpoint_(ep)
        {
        }

        friend detail::void_op_base<connect_awaitable>;

        udp_socket& s_;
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
        friend udp_socket;

        wait_awaitable(udp_socket& s, wait_type w) noexcept : s_(s), w_(w) {}

        friend detail::void_op_base<wait_awaitable>;

        udp_socket& s_;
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

    /// Represent the awaitable returned by @ref send.
    struct send_awaitable : detail::bytes_op_base<send_awaitable>
    {
    private:
        friend udp_socket;

        send_awaitable(
            udp_socket& s, detail::buffer_param buf, int flags = 0) noexcept
            : s_(s)
            , buf_(buf)
            , flags_(flags)
        {
        }

        friend detail::bytes_op_base<send_awaitable>;

        udp_socket& s_;
        detail::buffer_param buf_;
        int flags_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::op_write);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().send(
                std::move(cont), ex, buf_, flags_, token, &ec_, &bytes_);
        }
    };

    /// Represent the awaitable returned by @ref recv.
    struct recv_awaitable : detail::bytes_op_base<recv_awaitable>
    {
    private:
        friend udp_socket;

        recv_awaitable(
            udp_socket& s, detail::buffer_param buf, int flags = 0) noexcept
            : s_(s)
            , buf_(buf)
            , flags_(flags)
        {
        }

        friend detail::bytes_op_base<recv_awaitable>;

        udp_socket& s_;
        detail::buffer_param buf_;
        int flags_;

        detail::op_slot* busy_flag() const noexcept
        {
            return s_.busy_flag(detail::op_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return s_.get().recv(
                std::move(cont), ex, buf_, flags_, token, &ec_, &bytes_);
        }
    };

public:
    /** Closes the socket if open, cancelling any pending operations.
    */
    ~udp_socket() override;

    /** Construct a socket from an execution context.

        @param ctx The execution context that owns this socket.
    */
    explicit udp_socket(capy::execution_context& ctx);

    /** Construct a socket from an executor.

        The socket is associated with the executor's context.

        @param ex The executor whose context owns the socket.
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, udp_socket>) &&
        capy::Executor<Ex>
    explicit udp_socket(Ex const& ex) : udp_socket(ex.context())
    {
    }

    /** Transfers ownership of the socket resources.

        @param other The socket to move from.
    */
    udp_socket(udp_socket&& other) noexcept : io_object(std::move(other)) {}

    /** Closes any existing socket and transfers ownership.

        @param other The socket to move from.
        @return Reference to this socket.
    */
    udp_socket& operator=(udp_socket&& other) noexcept
    {
        if (this != &other)
        {
            close();
            h_ = std::move(other.h_);
        }
        return *this;
    }

    /// Copy construction is disabled; the handle is uniquely owned.
    udp_socket(udp_socket const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    udp_socket& operator=(udp_socket const&) = delete;

    /** Open the socket.

        Creates a UDP socket and associates it with the platform
        reactor.

        Failures such as descriptor exhaustion are normal runtime
        conditions and are reported through the returned error code.
        Opening an already-open socket is a no-op that reports
        success.

        @param f The address family (IPv4 or IPv6). Defaults to
            `family::v4`.

        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code open(family f = family::v4) noexcept;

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

    /** Bind the socket to a local endpoint.

        Associates the socket with a local address and port.
        Required before calling `recv_from`.

        @param ep The local endpoint to bind to.

        @return Error code on failure, empty on success.

        A closed socket reports `errc::bad_file_descriptor`.
    */
    [[nodiscard]] std::error_code bind(endpoint ep) noexcept;

    /** Disable sends or receives on the socket.

        Failures such as an unconnected socket are normal runtime
        conditions and are reported through the returned error
        code. A closed socket reports `errc::bad_file_descriptor`.

        @param what Determines which operations are no longer
            allowed.

        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code shutdown(shutdown_type what) noexcept;

    /** Cancel any pending asynchronous operations.

        Operations still in flight complete with
        `errc::operation_canceled`; an operation whose result is
        already decided reports that result. Check
        `ec == cond::canceled` for portable comparison.
    */
    void cancel() noexcept;

    /** Get the native socket handle.

        @return The native socket handle, or -1 if not open.
    */
    native_handle_type native_handle() const noexcept;

    /** Assign an existing native socket to this object.

        Adopts a UDP socket created outside the library — received
        from another process, inherited, or made natively — and
        registers it with the backend. The socket must be a datagram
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

    /** Set a socket option.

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

    /** Get the local endpoint of the socket.

        @return The local endpoint, or a default endpoint if not bound.
    */
    endpoint local_endpoint() const noexcept;

    /** Send a datagram to the specified destination.

        @param buf The buffer containing data to send.
        @param dest The destination endpoint.
        @param flags Message flags (e.g. message_flags::do_not_route).

        @return An awaitable that completes with
            `results<std::size_t>`.

        A closed socket reports `errc::bad_file_descriptor`.
    */
    template<capy::ConstBufferSequence Buffers>
    [[nodiscard]] auto
    send_to(Buffers const& buf, endpoint dest, corosio::message_flags flags)
    {
        send_to_awaitable aw(*this, buf, dest, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::ConstBufferSequence Buffers>
    [[nodiscard]] auto send_to(Buffers const& buf, endpoint dest)
    {
        return send_to(buf, dest, corosio::message_flags::none);
    }

    /** Receive a datagram and capture the sender's endpoint.

        @param buf The buffer to receive data into.
        @param source Reference to an endpoint that receives
            the sender's address on successful completion.
        @param flags Message flags (e.g. message_flags::peek).

        @return An awaitable that completes with
            `results<std::size_t>`.

        A closed socket reports `errc::bad_file_descriptor`.
    */
    template<capy::MutableBufferSequence Buffers>
    [[nodiscard]] auto recv_from(
        Buffers const& buf, endpoint& source, corosio::message_flags flags)
    {
        recv_from_awaitable aw(*this, buf, source, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::MutableBufferSequence Buffers>
    [[nodiscard]] auto recv_from(Buffers const& buf, endpoint& source)
    {
        return recv_from(buf, source, corosio::message_flags::none);
    }

    /** Initiate an asynchronous connect to set the default peer.

        If the socket is not already open, it is opened automatically
        using the address family of @p ep.

        @param ep The remote endpoint to connect to.

        @return An awaitable that completes with `results<>`.

        If the socket needs to be opened and the open fails, the
        awaitable completes immediately with that error.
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
        direction, or an error condition is reported. No bytes
        are transferred.

        The operation supports cancellation via `std::stop_token`.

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

    /** Send a datagram to the connected peer.

        @param buf The buffer containing data to send.
        @param flags Message flags.

        @return An awaitable that completes with
            `results<std::size_t>`.

        A closed socket reports `errc::bad_file_descriptor`.
    */
    template<capy::ConstBufferSequence Buffers>
    [[nodiscard]] auto send(Buffers const& buf, corosio::message_flags flags)
    {
        send_awaitable aw(*this, buf, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::ConstBufferSequence Buffers>
    [[nodiscard]] auto send(Buffers const& buf)
    {
        return send(buf, corosio::message_flags::none);
    }

    /** Receive a datagram from the connected peer.

        @param buf The buffer to receive data into.
        @param flags Message flags (e.g. message_flags::peek).

        @return An awaitable that completes with
            `results<std::size_t>`.

        A closed socket reports `errc::bad_file_descriptor`.
    */
    template<capy::MutableBufferSequence Buffers>
    [[nodiscard]] auto recv(Buffers const& buf, corosio::message_flags flags)
    {
        recv_awaitable aw(*this, buf, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::MutableBufferSequence Buffers>
    [[nodiscard]] auto recv(Buffers const& buf)
    {
        return recv(buf, corosio::message_flags::none);
    }

    /** Get the remote endpoint of the socket.

        Returns the address and port of the connected peer.

        @return The remote endpoint, or a default endpoint if
            not connected.
    */
    endpoint remote_endpoint() const noexcept;

protected:
    /// Construct from a pre-built handle (for native_udp_socket).
    explicit udp_socket(io_object::handle h) noexcept : io_object(std::move(h))
    {
    }

private:
    /// Open the socket for the given protocol triple.
    [[nodiscard]] std::error_code
    open_for_family(int family, int type, int protocol) noexcept;

    inline implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_UDP_SOCKET_HPP
