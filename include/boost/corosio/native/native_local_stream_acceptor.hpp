//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_NATIVE_LOCAL_STREAM_ACCEPTOR_HPP
#define BOOST_COROSIO_NATIVE_NATIVE_LOCAL_STREAM_ACCEPTOR_HPP

#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/native/native_local_stream_socket.hpp>
#include <boost/corosio/backend.hpp>
#include <boost/corosio/detail/op_base.hpp>

#ifndef BOOST_COROSIO_MRDOCS
#if BOOST_COROSIO_HAS_EPOLL
#include <boost/corosio/native/detail/epoll/epoll_types.hpp>
#endif

#if BOOST_COROSIO_HAS_SELECT
#include <boost/corosio/native/detail/select/select_types.hpp>
#endif

#if BOOST_COROSIO_HAS_KQUEUE
#include <boost/corosio/native/detail/kqueue/kqueue_types.hpp>
#endif

#if BOOST_COROSIO_HAS_URING
#include <boost/corosio/native/detail/uring/uring_types.hpp>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_local_stream_acceptor_service.hpp>
#endif
#endif // !BOOST_COROSIO_MRDOCS

namespace boost::corosio {

/** Accepts Unix domain stream connections, calling the backend directly.

    This class template inherits from @ref local_stream_acceptor. It
    shadows both `accept` overloads (the peer-reference form and the
    move-return form) with versions that call the backend implementation
    directly. The compiler can then inline through the entire call
    chain. The move-return form yields a
    @ref native_local_stream_socket so subsequent I/O on the peer
    is also devirtualized.

    Non-async operations (`listen`, `close`, `cancel`) remain
    unchanged and dispatch through the compiled library.

    A `native_local_stream_acceptor` IS-A `local_stream_acceptor`
    and can be passed to any function expecting
    `local_stream_acceptor&`.

    @tparam Backend A backend tag value (e.g., `epoll`).

    @par Thread Safety
    Same as @ref local_stream_acceptor.

    @see @ref local_stream_acceptor, @ref epoll_t, @ref iocp_t
*/
template<auto Backend>
class native_local_stream_acceptor : public local_stream_acceptor
{
    using backend_type = decltype(Backend);
    using impl_type    = typename backend_type::local_stream_acceptor_type;
    using service_type =
        typename backend_type::local_stream_acceptor_service_type;

    impl_type& get_impl() noexcept
    {
        return *static_cast<impl_type*>(h_.get());
    }

    struct native_wait_awaitable : detail::void_op_base<native_wait_awaitable>
    {
        native_local_stream_acceptor& acc_;
        wait_type w_;

        native_wait_awaitable(
            native_local_stream_acceptor& acc, wait_type w) noexcept
            : acc_(acc)
            , w_(w)
        {
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get_impl().wait(
                std::move(cont), ex, w_, token, &this->ec_);
        }
    };

    struct native_accept_awaitable
        : detail::void_op_base<native_accept_awaitable>
    {
        native_local_stream_acceptor& acc_;
        local_stream_socket& peer_;
        mutable io_object::implementation* peer_impl_ = nullptr;

        native_accept_awaitable(
            native_local_stream_acceptor& acc,
            local_stream_socket& peer) noexcept
            : acc_(acc)
            , peer_(peer)
        {
        }

        // A peer accepted for an awaiter that never resumed is closed
        // here, or nothing would own it.
        ~native_accept_awaitable()
        {
            if (peer_impl_)
                discard_peer(acc_, peer_impl_);
        }

        [[nodiscard]] capy::results<> await_resume() const noexcept
        {
            if (!this->ec_)
                acc_.reset_peer_impl(peer_, std::exchange(peer_impl_, nullptr));
            return {this->ec_};
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get_impl().accept(
                std::move(cont), ex, token, &this->ec_, &peer_impl_);
        }
    };

    struct native_move_accept_awaitable
        : detail::void_op_base<native_move_accept_awaitable>
    {
        native_local_stream_acceptor& acc_;
        mutable io_object::implementation* peer_impl_ = nullptr;

        explicit native_move_accept_awaitable(
            native_local_stream_acceptor& acc) noexcept
            : acc_(acc)
        {
        }

        // A peer accepted for an awaiter that never resumed is closed
        // here, or nothing would own it.
        ~native_move_accept_awaitable()
        {
            if (peer_impl_)
                discard_peer(acc_, peer_impl_);
        }

        [[nodiscard]] capy::results<native_local_stream_socket<Backend>>
        await_resume() const noexcept
        {
            if (this->ec_ || !peer_impl_)
                return {this->ec_, native_local_stream_socket<Backend>()};

            using peer_service_type =
                typename native_local_stream_socket<Backend>::service_type;
            auto& ctx = acc_.context();
            return {
                this->ec_,
                native_local_stream_socket<Backend>(handle(
                    ctx, ctx.template use_service<peer_service_type>(),
                    std::exchange(peer_impl_, nullptr)))};
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return acc_.get_impl().accept(
                std::move(cont), ex, token, &this->ec_, &peer_impl_);
        }
    };

public:
    /** Construct a native acceptor from an execution context.

        @param ctx The execution context that owns this acceptor.
    */
    explicit native_local_stream_acceptor(capy::execution_context& ctx)
        : local_stream_acceptor(handle(ctx, ctx.use_service<service_type>()), ctx)
    {
    }

    /** Construct a native acceptor from an executor.

        @param ex The executor whose context owns the acceptor.
    */
    template<class Ex>
        requires(!std::same_as<
                    std::remove_cvref_t<Ex>,
                    native_local_stream_acceptor>) &&
        capy::Executor<Ex>
    explicit native_local_stream_acceptor(Ex const& ex)
        : native_local_stream_acceptor(ex.context())
    {
    }

    /** Construct a native acceptor that is open, bound, and listening.

        Creates a fully bound listening acceptor in a single
        expression, throwing the codes the piecewise `open()` +
        `bind()` + `listen()` path returns.

        @param ctx The execution context that owns this acceptor.
        @param ep The local endpoint to bind to.
        @param backlog The maximum pending connection queue length.

        @throws std::system_error on open, bind, or listen failure.
    */
    native_local_stream_acceptor(
        capy::execution_context& ctx,
        corosio::local_endpoint ep,
        int backlog = 128)
        : local_stream_acceptor(
              handle(ctx, ctx.use_service<service_type>()),
              ctx,
              std::move(ep),
              backlog)
    {
    }

    /** Construct a native acceptor that is open, bound, and listening.

        @param ex The executor whose context owns the acceptor.
        @param ep The local endpoint to bind to.
        @param backlog The maximum pending connection queue length.

        @tparam Ex A type satisfying @ref capy::Executor.

        @throws std::system_error on open, bind, or listen failure.
    */
    template<class Ex>
        requires capy::Executor<Ex>
    native_local_stream_acceptor(
        Ex const& ex, corosio::local_endpoint ep, int backlog = 128)
        : native_local_stream_acceptor(ex.context(), std::move(ep), backlog)
    {
    }

    /// Move construct.
    native_local_stream_acceptor(native_local_stream_acceptor&&) noexcept =
        default;

    /// Move assign.
    native_local_stream_acceptor&
    operator=(native_local_stream_acceptor&&) noexcept = default;

    /// Copy construction is disabled; the handle is uniquely owned.
    native_local_stream_acceptor(native_local_stream_acceptor const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    native_local_stream_acceptor&
    operator=(native_local_stream_acceptor const&) = delete;

    /** Asynchronously accept an incoming connection.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_stream_acceptor::accept.

        @param peer The socket to receive the accepted connection.

        @return An awaitable yielding `results<>`.

        A closed or moved-from acceptor reports
        `errc::bad_file_descriptor`.

        Both this acceptor and @p peer must outlive the returned
        awaitable.
    */
    [[nodiscard]] auto accept(local_stream_socket& peer)
    {
        native_accept_awaitable aw(*this, peer);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /** Asynchronously accept an incoming connection, returning the peer.

        Calls the backend implementation directly, bypassing virtual
        dispatch. The accepted peer is returned as a
        @ref native_local_stream_socket so that subsequent I/O on it
        is also devirtualized.

        @return An awaitable yielding
            `results<native_local_stream_socket<Backend>>`.

        A closed or moved-from acceptor reports
        `errc::bad_file_descriptor`.
        On failure the returned socket is default-constructed and not
        open. It has no context, so it may only be destroyed, assigned,
        or checked with `is_open()`.

        This acceptor must outlive the returned awaitable.
    */
    [[nodiscard]] auto accept()
    {
        native_move_accept_awaitable aw(*this);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /** Asynchronously wait for the acceptor to be ready.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_stream_acceptor::wait.

        @param w The wait direction (typically `wait_type::read`).

        @return An awaitable yielding `results<>`.
    */
    [[nodiscard]] auto wait(wait_type w)
    {
        native_wait_awaitable aw(*this, w);
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_NATIVE_NATIVE_LOCAL_STREAM_ACCEPTOR_HPP
