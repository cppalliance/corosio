//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_BACKEND_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_BACKEND_HPP

/* Reactor backend: acceptor accept() implementation.

   Contains the accept() method body for reactor_acceptor_impl,
   which needs all socket/service types to be complete. Included
   by per-backend type files (epoll_types.hpp, etc.) after all
   named types are defined.
*/

#include <boost/corosio/native/detail/reactor/reactor_service_finals.hpp>
#include <boost/corosio/native/detail/reactor/reactor_op_complete.hpp>
#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>

namespace boost::corosio::detail {

// ============================================================
// Acceptor accept() implementation
// ============================================================

template<
    class Derived,
    class Traits,
    class Service,
    class SocketFinal,
    class AccImplBase,
    class Endpoint>
std::coroutine_handle<>
reactor_acceptor_impl<
    Derived,
    Traits,
    Service,
    SocketFinal,
    AccImplBase,
    Endpoint>::
    accept(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token token,
        std::error_code* ec,
        io_object::implementation** impl_out)
{
    sockaddr_storage peer_storage{};
    socklen_t peer_addrlen = 0;

    int accepted =
        Traits::accept_policy::do_accept(this->fd_, peer_storage, peer_addrlen);

    if (accepted >= 0)
    {
        {
            conditionally_enabled_mutex::scoped_lock lock(
                this->desc_state_.mutex);
            this->desc_state_.read_ready = false;
        }

        if (this->svc_.scheduler().try_consume_inline_budget())
        {
            if (setup_accepted_socket<SocketFinal>(
                    static_cast<Derived*>(this), accepted, peer_storage,
                    peer_addrlen, impl_out, ec))
            {
                *ec = {};
            }
            else
            {
                if (accepted >= 0)
                    ::close(accepted);
                if (impl_out)
                    *impl_out = nullptr;
            }
            return dispatch_coro(ex, std::move(cont));
        }

        auto& op = this->acc_;
        op.reset();
        op.cont     = std::move(cont);
        op.ex       = ex;
        op.ec_out   = ec;
        op.impl_out = impl_out;
        op.fd       = this->fd_;
        op.start(token, static_cast<Derived*>(this));
        op.accepted_fd  = accepted;
        op.peer_storage = peer_storage;
        op.peer_addrlen = peer_addrlen;
        op.complete(0, 0);
        op.object_ref_ = detail::object_ref(this);
        this->svc_.post(&op);
        return std::noop_coroutine();
    }

    int const accept_err = errno;
    auto& op             = this->acc_;
    op.reset();
    op.cont     = std::move(cont);
    op.ex       = ex;
    op.ec_out   = ec;
    op.impl_out = impl_out;
    op.fd       = this->fd_;
    op.start(token, static_cast<Derived*>(this));

    if (accept_err == EAGAIN || accept_err == EWOULDBLOCK)
    {
        op.object_ref_ = detail::object_ref(this);
        this->svc_.scheduler().work_started_for_io();

        // Posted after the descriptor lock is released: the scheduler
        // takes its own lock before descriptor locks.
        bool post_now = false;
        {
            conditionally_enabled_mutex::scoped_lock lock(
                this->desc_state_.mutex);
            bool io_done = false;
            if (this->desc_state_.read_ready)
            {
                this->desc_state_.read_ready = false;
                op.perform_io();
                io_done = (op.errn != EAGAIN && op.errn != EWOULDBLOCK);
                if (!io_done)
                    op.errn = 0;
            }

            if (io_done || op.cancelled.load(std::memory_order_acquire))
            {
                post_now = true;
            }
            else
            {
                this->desc_state_.read_op = &op;
                // Select watches reads only for parked ops; see
                // park_op.
                if constexpr (Traits::needs_park_notification)
                    this->svc_.scheduler().notify_reactor();
            }
        }
        if (post_now)
            this->svc_.scheduler().post_counted(&op);
        return std::noop_coroutine();
    }

    op.complete(accept_err, 0);
    op.object_ref_ = detail::object_ref(this);
    this->svc_.post(&op);
    return std::noop_coroutine();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_BACKEND_HPP
