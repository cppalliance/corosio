//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_OP_BASE_HPP
#define BOOST_COROSIO_DETAIL_OP_BASE_HPP

#include <boost/capy/error.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/await_context.hpp>

#include <coroutine>
#include <cstddef>
#include <stop_token>
#include <system_error>

namespace boost::corosio::detail {

/* CRTP base for awaitables that return results<std::size_t>.

   Derived classes must provide:

     std::coroutine_handle<> dispatch(
         capy::coro_chain&& cont,
         capy::executor_ref ex,
         std::stop_token const& token) const;

   which forwards to the backend implementation method, passing
   token, &ec_, and &bytes_ as the cancellation/output parameters.
*/
template<class Derived>
class bytes_op_base
{
    friend Derived;
    bytes_op_base() = default;

public:
    mutable std::error_code ec_;
    mutable std::size_t bytes_ = 0;

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch
        // (e.g. a closed object); complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<std::size_t> await_resume() const noexcept
    {
        return {ec_, bytes_};
    }

    auto await_suspend(std::coroutine_handle<> h, capy::await_context const* env)
        -> std::coroutine_handle<>
    {
        // A pre-stopped token short-circuits before dispatch so no I/O
        // is performed. A stop landing after dispatch is decoded by the
        // backend, and a completed transfer is reported verbatim: the
        // stream contracts forbid discarding the byte count.
        if (env->stop_token.stop_requested())
        {
            ec_ = capy::error::canceled;
            return h;
        }
        return static_cast<Derived const*>(this)->dispatch(
            env->park(h), env->executor, env->stop_token);
    }
};

/* CRTP base for awaitables that return results<Value> for a
   moved-out result object.

   Derived classes must provide:

     std::coroutine_handle<> dispatch(
         capy::coro_chain&& cont,
         capy::executor_ref ex,
         std::stop_token const& token) const;

   which forwards to the backend implementation method, passing token
   and &ec_, and either &value_ for the backend to fill (as the signal
   set does) or nothing, with the derived await_resume filling value_
   instead (as the resolver does).
*/
template<class Derived, class Value>
class value_op_base
{
    friend Derived;
    value_op_base() = default;

public:
    mutable std::error_code ec_;
    mutable Value value_{};

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch;
        // complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<Value> await_resume() const noexcept
    {
        return {ec_, std::move(value_)};
    }

    auto await_suspend(std::coroutine_handle<> h, capy::await_context const* env)
        -> std::coroutine_handle<>
    {
        // A pre-stopped token short-circuits before dispatch; a stop
        // landing after dispatch leaves the completed result intact.
        if (env->stop_token.stop_requested())
        {
            ec_ = capy::error::canceled;
            return h;
        }
        return static_cast<Derived const*>(this)->dispatch(
            env->park(h), env->executor, env->stop_token);
    }
};

/* CRTP base for awaitables that return results<>.

   Derived classes must provide:

     std::coroutine_handle<> dispatch(
         capy::coro_chain&& cont,
         capy::executor_ref ex,
         std::stop_token const& token) const;

   which forwards to the backend implementation method, passing
   token and &ec_ as the cancellation/output parameters.
*/
template<class Derived>
class void_op_base
{
    friend Derived;
    void_op_base() = default;

public:
    mutable std::error_code ec_;

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch
        // (e.g. auto-open); complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<> await_resume() const noexcept
    {
        return {ec_};
    }

    auto await_suspend(std::coroutine_handle<> h, capy::await_context const* env)
        -> std::coroutine_handle<>
    {
        // A pre-stopped token short-circuits before dispatch; a stop
        // landing after dispatch leaves the completed result intact.
        if (env->stop_token.stop_requested())
        {
            ec_ = capy::error::canceled;
            return h;
        }
        return static_cast<Derived const*>(this)->dispatch(
            env->park(h), env->executor, env->stop_token);
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_DETAIL_OP_BASE_HPP
