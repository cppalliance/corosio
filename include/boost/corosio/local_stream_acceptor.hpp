//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_LOCAL_STREAM_ACCEPTOR_HPP
#define BOOST_COROSIO_LOCAL_STREAM_ACCEPTOR_HPP

#include <boost/corosio/family.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/capy/results.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/concept/executor.hpp>

#include <system_error>
#include <utility>

#include <cassert>
#include <concepts>
#include <boost/capy/ex/coro_chain.hpp>

#include <coroutine>
#include <cstddef>
#include <stop_token>
#include <type_traits>

namespace boost::corosio {

/** Controls whether @ref local_stream_acceptor::bind() unlinks
    an existing socket path before binding.
*/
enum class bind_option
{
    /// Bind without touching the socket path.
    none,
    /** Remove a socket file left at the path before binding.

        Only a socket file is removed; any other file at the path is
        kept, and the bind then fails as in use. Ignored for abstract
        paths.
    */
    unlink_existing
};

/** Accepts inbound Unix domain stream connections, from a coroutine.

    This class provides asynchronous Unix domain stream accept
    operations that return awaitable types. The acceptor binds
    to a local endpoint (filesystem path or abstract name) and
    listens for incoming connections.

    The library does NOT automatically unlink the socket path
    on close. Callers are responsible for removing the socket
    file before bind (via @ref bind_option::unlink_existing) or
    after close.

    @par Access Control
    A filesystem path is guarded only by the permissions of the
    directories above it. Bind in a directory the server owns and
    keeps private (mode 0700). In a world-writable directory such as
    `/tmp`, another local user can take the path first. An abstract
    name (Linux) has no permission check at all: any process in the
    same network namespace can connect to it, or bind it first. The
    library offers no peer-credential query. A server that must know
    who connected reads `SO_PEERCRED` (Linux) or calls `getpeereid`
    (BSD, macOS) on the accepted socket's `native_handle()`.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. One accept, through any overload, and one
    wait of each direction may be in flight at once. Another of the same
    kind, started before the first's caller resumed, completes
    immediately with `std::errc::operation_in_progress` and leaves the
    first undisturbed.

    @par Example
    @par !example bind_listen_accept
*/
class BOOST_COROSIO_DECL local_stream_acceptor : public io_object
{
    struct wait_awaitable : detail::void_op_base<wait_awaitable>
    {
    private:
        friend local_stream_acceptor;

        wait_awaitable(local_stream_acceptor& acc, wait_type w) noexcept
            : acc_(acc)
            , w_(w)
        {
        }

        friend detail::void_op_base<wait_awaitable>;

        local_stream_acceptor& acc_;
        wait_type w_;

        detail::op_slot* busy_flag() const noexcept
        {
            return acc_.busy_flag(detail::wait_kind(w_));
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get().wait(std::move(cont), ex, w_, token, &ec_);
        }
    };

    struct move_accept_awaitable : detail::void_op_base<move_accept_awaitable>
    {
    private:
        friend local_stream_acceptor;
        friend detail::void_op_base<move_accept_awaitable>;

        local_stream_acceptor& acc_;
        mutable handle peer_h_;

        detail::op_slot* busy_flag() const noexcept
        {
            return acc_.busy_flag(detail::op_read);
        }

        explicit move_accept_awaitable(local_stream_acceptor& acc) noexcept
            : acc_(acc)
        {
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get().accept(
                std::move(cont), ex, token, &this->ec_, peer_h_.get());
        }

    public:
        [[nodiscard]] capy::results<local_stream_socket>
        await_resume() const noexcept
        {
            this->busy_.release();
            return take_peer(this->ec_, peer_h_);
        }
    };

    struct accept_awaitable : detail::void_op_base<accept_awaitable>
    {
    private:
        friend local_stream_acceptor;
        friend detail::void_op_base<accept_awaitable>;

        local_stream_acceptor& acc_;
        local_stream_socket& peer_;
        mutable handle peer_h_;

        detail::op_slot* busy_flag() const noexcept
        {
            return acc_.busy_flag(detail::op_read);
        }

        accept_awaitable(
            local_stream_acceptor& acc, local_stream_socket& peer) noexcept
            : acc_(acc)
            , peer_(peer)
        {
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get().accept(
                std::move(cont), ex, token, &this->ec_, peer_h_.get());
        }

    public:
        [[nodiscard]] capy::results<> await_resume() const noexcept
        {
            this->busy_.release();
            if (!this->ec_ && peer_h_)
                peer_.h_ = std::move(peer_h_);
            return {this->ec_};
        }
    };

public:
    /** Closes the acceptor if open, cancelling any pending operations.
    */
    ~local_stream_acceptor() override;

    /** Construct an acceptor from an execution context.

        @param ctx The execution context that owns this acceptor.
    */
    explicit local_stream_acceptor(capy::execution_context& ctx);

    /** Convenience constructor: open + bind + listen.

        Creates a fully-bound listening acceptor in a single
        expression, throwing the codes the piecewise `open()` +
        `bind()` + `listen()` path returns.

        @param ctx The execution context that owns this acceptor.
        @param ep The local endpoint to bind to.
        @param backlog The maximum pending connection queue length.

        @throws std::system_error on open, bind, or listen failure.
    */
    local_stream_acceptor(
        capy::execution_context& ctx,
        corosio::local_endpoint ep,
        int backlog = 128);

    /** Construct an acceptor from an executor.

        The acceptor is associated with the executor's context.

        @param ex The executor whose context owns the acceptor.

        @tparam Ex A type satisfying @ref capy::Executor. Must not
            be `local_stream_acceptor` itself (disables implicit
            conversion from move).
    */
    template<class Ex>
        requires(!std::
                     same_as<std::remove_cvref_t<Ex>, local_stream_acceptor>) &&
        capy::Executor<Ex>
    explicit local_stream_acceptor(Ex const& ex)
        : local_stream_acceptor(ex.context())
    {
    }

    /** Convenience constructor from an executor.

        @param ex The executor whose context owns the acceptor.
        @param ep The local endpoint to bind to.
        @param backlog The maximum pending connection queue length.

        @tparam Ex A type satisfying @ref capy::Executor.

        @throws std::system_error on open, bind, or listen failure.
    */
    template<class Ex>
        requires capy::Executor<Ex>
    local_stream_acceptor(
        Ex const& ex, corosio::local_endpoint ep, int backlog = 128)
        : local_stream_acceptor(ex.context(), std::move(ep), backlog)
    {
    }

    /** Transfers ownership of the acceptor resources from another
        acceptor.

        @param other The acceptor to move from.

        @pre No awaitables returned by @p other's methods exist.
        @pre The execution context associated with @p other must
            outlive this acceptor.
    */
    local_stream_acceptor(local_stream_acceptor&& other) noexcept
        : local_stream_acceptor(other.ctx_, std::move(other))
    {
    }

    /** Closes any existing acceptor and transfers ownership from
        another acceptor. Both acceptors must share the same
        execution context.

        @param other The acceptor to move from.

        @return Reference to this acceptor.

        @pre `&ctx_ == &other.ctx_` (same execution context).
        @pre No awaitables returned by either `*this` or @p other's
            methods exist.
    */
    local_stream_acceptor& operator=(local_stream_acceptor&& other) noexcept
    {
        assert(
            &ctx_ == &other.ctx_ &&
            "move-assign requires the same execution_context");
        if (this != &other)
        {
            close();
            io_object::operator=(std::move(other));
        }
        return *this;
    }

    /// Copy construction is disabled; the handle is uniquely owned.
    local_stream_acceptor(local_stream_acceptor const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    local_stream_acceptor& operator=(local_stream_acceptor const&) = delete;

    /** Create the acceptor socket.

        Failures such as descriptor exhaustion are normal runtime
        conditions and are reported through the returned error code.


        @return The error code, empty on success.
    */
    [[nodiscard]] std::error_code open() noexcept;

    /** Bind to a local endpoint.

        @param ep The local endpoint (path) to bind to.
        @param opt Bind options. Pass bind_option::unlink_existing
            to unlink the socket path before binding (ignored for
            abstract sockets and empty endpoints).

        @return An error code on failure, empty on success.

        A closed acceptor reports `errc::bad_file_descriptor`.
    */
    [[nodiscard]] std::error_code bind(
        corosio::local_endpoint ep,
        bind_option opt = bind_option::none) noexcept;

    /** Start listening for incoming connections.

        @param backlog The maximum pending connection queue length.

        @return An error code on failure, empty on success.

        A closed acceptor reports `errc::bad_file_descriptor`.
    */
    [[nodiscard]] std::error_code listen(int backlog = 128) noexcept;

    /** Close the acceptor.

        Cancels any pending accept operations and releases the
        underlying socket. Has no effect if the acceptor is not
        open.

        @post is_open() == false
    */
    void close() noexcept;

    /** Check if the acceptor has an open socket handle.

        @return `true` if the acceptor holds an open handle.
    */
    bool is_open() const noexcept
    {
        return h_ && get().is_open();
    }

    /** Initiate an asynchronous accept into an existing socket.

        Completes when a new connection is available. On success
        @p peer is reset to the accepted connection. Only one
        accept may be in flight at a time; another completes
        immediately with `std::errc::operation_in_progress`.

        @throws std::bad_alloc If the accepted socket cannot be
            allocated; nothing is accepted.

        @param peer The socket to receive the accepted connection.

        @par Cancellation
        Supports cancellation via stop_token or cancel().
        On cancellation, yields `capy::cond::canceled` and
        @p peer is not modified.

        @return An awaitable that completes with `results<>`.

        A closed acceptor reports `errc::bad_file_descriptor`.
    */
    [[nodiscard]] auto accept(local_stream_socket& peer)
    {
        accept_awaitable aw(*this, peer);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        else
            aw.peer_h_ = make_peer(*this);
        return aw;
    }

    /** Wait for an incoming connection or readiness condition.

        Suspends until the listen socket is ready in the
        requested direction. For `wait_type::read`, completion
        signals that a subsequent @ref accept succeeds
        without blocking. A connection already queued when the
        wait begins completes it immediately. No connection is
        consumed.

        @par Thread Safety
        A read wait and an error wait may be pending at once. Another
        wait of a direction already pending completes immediately with
        `std::errc::operation_in_progress`.

        @note `wait_type::write` is not usable on an acceptor:
        writability carries no meaning for a listening socket, so
        the wait fails with `errc::operation_not_supported` on
        every backend.

        @param w The wait direction.

        @return An awaitable that completes with `results<>`.

        A closed acceptor completes with `errc::bad_file_descriptor`.

        @pre This acceptor must outlive the returned awaitable.
    */
    [[nodiscard]] auto wait(wait_type w)
    {
        wait_awaitable aw(*this, w);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /** Initiate an asynchronous accept, returning the socket.

        Completes when a new connection is available. Only one
        accept may be in flight at a time; another completes
        immediately with `std::errc::operation_in_progress`.

        @par Cancellation
        Supports cancellation via stop_token or cancel().
        On cancellation, yields `capy::cond::canceled` with
        a default-constructed socket.

        @throws std::bad_alloc If the accepted socket cannot be
            allocated; nothing is accepted.

        @return An awaitable that completes with
            results<`local_stream_socket`>.

        A closed acceptor reports `errc::bad_file_descriptor`.
        On failure the returned socket is default-constructed and not
        open. It has no context, so it may only be destroyed, assigned,
        or checked with `is_open()`.
    */
    [[nodiscard]] auto accept()
    {
        move_accept_awaitable aw(*this);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        else
            aw.peer_h_ = make_peer(*this);
        return aw;
    }

    /** Cancel pending asynchronous accept operations.

        Outstanding accept operations complete with
        @c capy::cond::canceled. Safe to call when no
        operations are pending (no-op).
    */
    void cancel() noexcept;

    /** Release ownership of the native socket handle.

        Deregisters the acceptor from the reactor and cancels
        pending operations without closing the descriptor. The
        caller takes ownership of the returned handle.

        A closed object reports `errc::bad_file_descriptor` and the
        returned handle is the invalid sentinel ( -1, or
        `INVALID_SOCKET` on Windows ), never zero.

        @note With the IOCP backend, a socket released while operations
        on it are in flight stays bound to this context's completion
        port for good. Windows refuses to unbind a handle with I/O
        outstanding, so no context, this one included, can assign it
        afterwards. Its cancelled operations still complete normally.

        @return The error code and the native handle.

        @post is_open() == false
    */
    [[nodiscard]] capy::results<native_handle_type> release() noexcept;

    /** Get the native socket handle.

        @return The native socket handle, or -1/INVALID_SOCKET if not
            open.

        @pre None. May be called on closed acceptors.
    */
    native_handle_type native_handle() const noexcept;

    /** Assign an existing native socket to this acceptor.

        Adopts a listening socket created outside the library —
        received from a service manager, inherited, or made natively —
        and registers it with the backend. The socket must be a
        listening stream socket in the local IPC family. On POSIX,
        adoption sets `O_NONBLOCK` on the descriptor once it passes
        validation, and the flag stays set after `release()`. Nothing
        else is altered, and an fd that fails validation is left
        untouched. On Windows the socket must be overlapped-capable.
        Its `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode is left as it
        is, and a socket already in the mode is accepted.

        Adoption does not verify listen state; @ref accept reports the
        error if the socket is not listening.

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

    /** Return the local endpoint the acceptor is bound to.

        Safe to call in any state.

        @return The bound local endpoint, or a default-constructed
            endpoint if the acceptor is not open or not yet bound.
    */
    corosio::local_endpoint local_endpoint() const noexcept;

    /** Set a socket option on the acceptor.

        Applies a type-safe socket option to the underlying socket.
        The option type encodes the protocol level and option name.

        Fails with `errc::bad_file_descriptor` if the acceptor is not
        open, or with the error the operating system reports.

        @param opt The option to set.

        @tparam Option A socket option type providing static
            `level()` and `name()` members, and `data()` / `size()`
            accessors.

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

    /** Get a socket option from the acceptor.

        Retrieves the current value of a type-safe socket option.

        Fails with `errc::bad_file_descriptor` if the acceptor is not
        open, or with the error the operating system reports. On
        failure the option is value-initialized.

        @return The error code and the option value.

        @tparam Option A socket option type providing static
            `level()` and `name()` members, and `data()` / `size()`
            / `resize()` members.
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

    /** Backends derive from this to implement accept, option, and
        lifecycle management.
    */
    struct implementation : io_object::implementation
    {
        /** Initiate an asynchronous accept.

            On completion the backend sets @p *ec and, on
            success, installs the connection in @p peer.

            @param cont Continuation to resume on completion; it lives in
                the awaiting frame until then.
            @param ex Executor for dispatching the completion.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param peer A closed implementation from this acceptor's
                socket service, owned by the caller.
            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> accept(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token token,
            std::error_code* ec,
            io_object::implementation* peer) = 0;

        /** Initiate an asynchronous wait for acceptor readiness.

            Completes when the listen socket becomes ready for
            the specified direction. No connection is consumed.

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

        /// Return the cached local endpoint.
        virtual corosio::local_endpoint local_endpoint() const noexcept = 0;

        /// Return whether the underlying socket is open.
        virtual bool is_open() const noexcept = 0;

        /// Return the native handle, or the platform sentinel if closed.
        virtual native_handle_type native_handle() const noexcept = 0;

        /** Return the socket's address family.

            Local sockets have no IP family; implementations return
            `v4`, which the family-neutral options applicable to them
            ignore.

            @return The address family for option rendering.
        */
        virtual corosio::family family() const noexcept = 0;

        /// Release and return the native handle without closing.
        virtual native_handle_type release_socket() noexcept = 0;

        /// Cancel pending accept operations.
        virtual void cancel() noexcept = 0;

        /** Set a raw socket option.

            @param level The protocol level (e.g. `SOL_SOCKET`).
            @param optname The option name.
            @param data Pointer to the option value.
            @param size Size of the option value in bytes.

            @return The error code, empty on success.
        */
        virtual std::error_code set_option(
            int level,
            int optname,
            void const* data,
            std::size_t size) noexcept = 0;

        /** Get a raw socket option.

            @param level The protocol level (e.g. `SOL_SOCKET`).
            @param optname The option name.
            @param data Pointer to storage for the option value.
            @param size In/out size of the storage, in bytes.

            @return The error code, empty on success.
        */
        virtual std::error_code
        get_option(int level, int optname, void* data, std::size_t* size)
            const noexcept = 0;
    };

protected:
    /** Adopt an existing handle bound to a context.

        @param h The handle the acceptor takes ownership of.

        @param ctx The context the acceptor draws its service from.
    */
    local_stream_acceptor(handle h, capy::execution_context& ctx) noexcept
        : io_object(std::move(h))
        , ctx_(ctx)
    {
    }

    /** Adopt an existing handle, then open, bind, and listen.

        Lets a derived acceptor offer the convenience constructor while
        supplying its own service.

        @param h The handle the acceptor takes ownership of.
        @param ctx The context the acceptor draws its service from.
        @param ep The local endpoint to bind to.
        @param backlog The maximum pending connection queue length.

        @throws std::system_error on open, bind, or listen failure.
    */
    local_stream_acceptor(
        handle h,
        capy::execution_context& ctx,
        corosio::local_endpoint ep,
        int backlog);

    /** Move construct, rebinding to a context.

        @param ctx The context the acceptor draws its service from.

        @param other The acceptor to take the handle from.
    */
    local_stream_acceptor(
        capy::execution_context& ctx, local_stream_acceptor&& other) noexcept
        : io_object(std::move(other))
        , ctx_(ctx)
    {
    }

    /** Create the closed peer an accept installs its connection in.

        @throws std::bad_alloc If memory is exhausted.
    */
    static handle make_peer(local_stream_acceptor& acc);

    /// Give an accepted peer to the caller's socket; an empty handle does nothing.
    static void give_peer(local_stream_socket& peer, handle& h) noexcept
    {
        if (h)
            peer.h_ = std::move(h);
    }

    /// Return an accepted peer, or a socket with no context on failure.
    static capy::results<local_stream_socket>
    take_peer(std::error_code ec, handle& h) noexcept
    {
        if (ec || !h)
            return {ec, local_stream_socket()};
        return {ec, local_stream_socket(std::move(h))};
    }

private:
    capy::execution_context& ctx_;

    inline implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_LOCAL_STREAM_ACCEPTOR_HPP
