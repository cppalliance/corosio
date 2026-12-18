//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_NATIVE_LOCAL_DATAGRAM_SOCKET_HPP
#define BOOST_COROSIO_NATIVE_NATIVE_LOCAL_DATAGRAM_SOCKET_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/local_datagram_socket.hpp>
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
#endif // !BOOST_COROSIO_MRDOCS

namespace boost::corosio {

/** Sends and receives Unix domain datagrams, calling the backend directly.

    This class template inherits from @ref local_datagram_socket. It
    shadows the async operations (`send_to`, `recv_from`, `connect`,
    `send`, `recv`) with versions that call the backend implementation
    directly. The compiler can then inline through the entire call
    chain.

    Non-async operations (`open`, `close`, `cancel`, `bind`,
    socket options) remain unchanged and dispatch through the
    compiled library.

    A `native_local_datagram_socket` IS-A `local_datagram_socket`
    and can be passed to any function expecting
    `local_datagram_socket&`, in which case virtual dispatch is
    used transparently.

    @tparam Backend A backend tag value (e.g., `epoll`) whose type
        provides the concrete implementation types.

    @par Thread Safety
    Same as @ref local_datagram_socket.

    @par Example
    @par !example open_bind_recv

    @see @ref local_datagram_socket, @ref epoll_t, @ref iocp_t
*/
template<auto Backend>
class native_local_datagram_socket : public local_datagram_socket
{
    using backend_type = decltype(Backend);
    using impl_type    = typename backend_type::local_datagram_socket_type;
    using service_type = typename backend_type::local_datagram_service_type;

    impl_type& get_impl() noexcept
    {
        return *static_cast<impl_type*>(h_.get());
    }

    template<class ConstBufferSequence>
    struct native_send_to_awaitable
        : detail::bytes_op_base<native_send_to_awaitable<ConstBufferSequence>>
    {
        native_local_datagram_socket& self_;
        ConstBufferSequence buffers_;
        corosio::local_endpoint dest_;
        int flags_;

        native_send_to_awaitable(
            native_local_datagram_socket& self,
            ConstBufferSequence buffers,
            corosio::local_endpoint dest,
            int flags) noexcept
            : self_(self)
            , buffers_(std::move(buffers))
            , dest_(dest)
            , flags_(flags)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_write);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().send_to(
                std::move(cont), ex, buffers_, dest_, flags_, token, &this->ec_,
                &this->bytes_);
        }
    };

    template<class MutableBufferSequence>
    struct native_recv_from_awaitable
        : detail::bytes_op_base<
              native_recv_from_awaitable<MutableBufferSequence>>
    {
        native_local_datagram_socket& self_;
        MutableBufferSequence buffers_;
        corosio::local_endpoint& source_;
        int flags_;

        native_recv_from_awaitable(
            native_local_datagram_socket& self,
            MutableBufferSequence buffers,
            corosio::local_endpoint& source,
            int flags) noexcept
            : self_(self)
            , buffers_(std::move(buffers))
            , source_(source)
            , flags_(flags)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().recv_from(
                std::move(cont), ex, buffers_, &source_, flags_, token,
                &this->ec_, &this->bytes_);
        }
    };

    struct native_wait_awaitable : detail::void_op_base<native_wait_awaitable>
    {
        native_local_datagram_socket& self_;
        wait_type w_;

        native_wait_awaitable(
            native_local_datagram_socket& self, wait_type w) noexcept
            : self_(self)
            , w_(w)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::wait_kind(w_));
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().wait(
                std::move(cont), ex, w_, token, &this->ec_);
        }
    };

    struct native_connect_awaitable
        : detail::void_op_base<native_connect_awaitable>
    {
        native_local_datagram_socket& self_;
        corosio::local_endpoint endpoint_;

        native_connect_awaitable(
            native_local_datagram_socket& self,
            corosio::local_endpoint ep) noexcept
            : self_(self)
            , endpoint_(ep)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_connect);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().connect(
                std::move(cont), ex, endpoint_, token, &this->ec_);
        }
    };

    template<class ConstBufferSequence>
    struct native_send_awaitable
        : detail::bytes_op_base<native_send_awaitable<ConstBufferSequence>>
    {
        native_local_datagram_socket& self_;
        ConstBufferSequence buffers_;
        int flags_;

        native_send_awaitable(
            native_local_datagram_socket& self,
            ConstBufferSequence buffers,
            int flags) noexcept
            : self_(self)
            , buffers_(std::move(buffers))
            , flags_(flags)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_write);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().send(
                std::move(cont), ex, buffers_, flags_, token, &this->ec_,
                &this->bytes_);
        }
    };

    template<class MutableBufferSequence>
    struct native_recv_awaitable
        : detail::bytes_op_base<native_recv_awaitable<MutableBufferSequence>>
    {
        native_local_datagram_socket& self_;
        MutableBufferSequence buffers_;
        int flags_;

        native_recv_awaitable(
            native_local_datagram_socket& self,
            MutableBufferSequence buffers,
            int flags) noexcept
            : self_(self)
            , buffers_(std::move(buffers))
            , flags_(flags)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().recv(
                std::move(cont), ex, buffers_, flags_, token, &this->ec_,
                &this->bytes_);
        }
    };

public:
    /** Construct a native socket from an execution context.

        @param ctx The execution context that owns this socket.
    */
    explicit native_local_datagram_socket(capy::execution_context& ctx)
        : local_datagram_socket(handle(ctx, ctx.use_service<service_type>()))
    {
    }

    /** Construct a native socket from an executor.

        @param ex The executor whose context owns the socket.
    */
    template<class Ex>
        requires(!std::same_as<
                    std::remove_cvref_t<Ex>,
                    native_local_datagram_socket>) &&
        capy::Executor<Ex>
    explicit native_local_datagram_socket(Ex const& ex)
        : native_local_datagram_socket(ex.context())
    {
    }

    /// Move construct.
    native_local_datagram_socket(native_local_datagram_socket&&) noexcept =
        default;

    /// Move assign.
    native_local_datagram_socket&
    operator=(native_local_datagram_socket&&) noexcept = default;

    /// Copy construction is disabled; the handle is uniquely owned.
    native_local_datagram_socket(native_local_datagram_socket const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    native_local_datagram_socket&
    operator=(native_local_datagram_socket const&) = delete;

    /** Send a datagram to the specified destination.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::send_to.

        @param buffers The buffer data to send.
        @param dest The destination endpoint.
        @param flags Message flags (e.g. `message_flags::do_not_route`).

        @return An awaitable yielding the error code and the byte count sent.
    */
    template<capy::ConstBufferSequence CB>
    [[nodiscard]] auto send_to(
        CB const& buffers,
        corosio::local_endpoint dest,
        corosio::message_flags flags)
    {
        native_send_to_awaitable<CB> aw(
            *this, buffers, dest, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::ConstBufferSequence CB>
    [[nodiscard]] auto send_to(CB const& buffers, corosio::local_endpoint dest)
    {
        return send_to(buffers, dest, corosio::message_flags::none);
    }

    /** Receive a datagram and capture the sender's endpoint.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::recv_from.

        @param buffers The buffers to receive into.
        @param source Output endpoint for the sender's address.
        @param flags Message flags (e.g. `message_flags::peek`).

        @return An awaitable yielding the error code and the byte count received.
    */
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto recv_from(
        MB const& buffers,
        corosio::local_endpoint& source,
        corosio::message_flags flags)
    {
        native_recv_from_awaitable<MB> aw(
            *this, buffers, source, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto
    recv_from(MB const& buffers, corosio::local_endpoint& source)
    {
        return recv_from(buffers, source, corosio::message_flags::none);
    }

    /** Asynchronously connect to set the default peer.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::connect.

        If the socket is not already open, it is opened automatically.

        @param ep The endpoint to set as the default destination.

        @return An awaitable yielding the error code.
    */
    [[nodiscard]] auto connect(corosio::local_endpoint ep)
    {
        native_connect_awaitable aw(*this, ep);
        if (!is_open())
            aw.ec_ = open();
        return aw;
    }

    /** Send a datagram to the connected peer.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::send.

        @param buffers The buffer data to send.
        @param flags Message flags (e.g. `message_flags::do_not_route`).

        @return An awaitable yielding the error code and the byte count sent.
    */
    template<capy::ConstBufferSequence CB>
    [[nodiscard]] auto send(CB const& buffers, corosio::message_flags flags)
    {
        native_send_awaitable<CB> aw(*this, buffers, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::ConstBufferSequence CB>
    [[nodiscard]] auto send(CB const& buffers)
    {
        return send(buffers, corosio::message_flags::none);
    }

    /** Receive a datagram from the connected peer.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::recv.

        @param buffers The buffers to receive into.
        @param flags Message flags (e.g. `message_flags::peek`).

        @return An awaitable yielding the error code and the byte count received.
    */
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto recv(MB const& buffers, corosio::message_flags flags)
    {
        native_recv_awaitable<MB> aw(*this, buffers, static_cast<int>(flags));
        if (!is_open())
            aw.ec_ = make_error_code(std::errc::bad_file_descriptor);
        return aw;
    }

    /// @overload
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto recv(MB const& buffers)
    {
        return recv(buffers, corosio::message_flags::none);
    }

    /** Asynchronously wait for the socket to be ready.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref local_datagram_socket::wait.

        @param w The wait direction (read, write, or error).

        @return An awaitable yielding `results<>`.
    */
    [[nodiscard]] auto wait(wait_type w)
    {
        return native_wait_awaitable(*this, w);
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_NATIVE_LOCAL_DATAGRAM_SOCKET_HPP
