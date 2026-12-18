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

#include <boost/corosio/detail/op_kind.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/await_context.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <stop_token>
#include <system_error>

namespace boost::corosio::detail {

/* Refuses a second awaited operation of one kind on one object.

   A derived awaitable opts in by providing

     op_slot* busy_flag() const noexcept;

   returning its object's slot for the operation's kind (see
   io_object::busy_flag), or nullptr when the object has no
   implementation. Awaitables without it, such as positional file
   I/O, allow any number in flight.

   The slot's address is kept from the claim because the object may
   be destroyed before its caller resumes. Its implementation is then
   pooled, not freed, so the address stays valid.

   Claim and release are a plain load and store: an atomic
   read-modify-write on every operation costs IOCP measurably. The
   guard is exact for what it exists to catch, a second operation
   started while the first is in flight. Two threads starting one kind
   at the same instant may both get through, and a release arriving
   after the implementation was recycled for another object may clear
   that object's mark; either only misses a misuse, and never refuses
   a valid operation. Relaxed ordering suffices: in a correct program
   the next operation of a kind starts after the previous caller
   resumed, which the completion's dispatch already orders.
*/
class op_busy
{
    mutable op_slot* slot_ = nullptr;

public:
    /* Claim `slot` for this, or return false when an operation of
       the same kind is already in flight. A null slot is never busy. */
    bool claim(op_slot* slot) const noexcept
    {
        if (!slot)
            return true;
        if (slot->load(std::memory_order_relaxed))
            return false;
        slot->store(true, std::memory_order_relaxed);
        slot_ = slot;
        return true;
    }

    // Not called when the frame is destroyed mid-await: the backend
    // may still own its record, and a stuck slot is the safe failure.
    void release() const noexcept
    {
        if (slot_)
            slot_->store(false, std::memory_order_relaxed);
        slot_ = nullptr;
    }
};

/** Release an operation's kind when the scope ends.

    For an `await_resume` that reads state the implementation shares
    between operations of its kind: the kind stays claimed until that
    read is done, and is released even when the read throws.
*/
struct op_busy_guard
{
    op_busy const& busy;

    ~op_busy_guard()
    {
        busy.release();
    }
};

/// Return the error a refused second operation completes with.
inline std::error_code
in_progress_error() noexcept
{
    return std::make_error_code(std::errc::operation_in_progress);
}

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

    // Inside a member, so friendship reaches a private busy_flag().
    op_slot* busy_slot() const noexcept
    {
        auto const& d = *static_cast<Derived const*>(this);
        if constexpr (requires { d.busy_flag(); })
            return d.busy_flag();
        else
            return nullptr;
    }

public:
    mutable std::error_code ec_;
    mutable std::size_t bytes_ = 0;
    op_busy busy_;

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch
        // (e.g. a closed object); complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<std::size_t> await_resume() const noexcept
    {
        busy_.release();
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
        auto const& d = *static_cast<Derived const*>(this);
        if (!busy_.claim(busy_slot()))
        {
            ec_ = in_progress_error();
            return h;
        }
        try
        {
            return d.dispatch(env->park(h), env->executor, env->stop_token);
        }
        catch (...)
        {
            busy_.release();
            throw;
        }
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

    // Inside a member, so friendship reaches a private busy_flag().
    op_slot* busy_slot() const noexcept
    {
        auto const& d = *static_cast<Derived const*>(this);
        if constexpr (requires { d.busy_flag(); })
            return d.busy_flag();
        else
            return nullptr;
    }

public:
    mutable std::error_code ec_;
    mutable Value value_{};
    op_busy busy_;

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch;
        // complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<Value> await_resume() const noexcept
    {
        busy_.release();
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
        auto const& d = *static_cast<Derived const*>(this);
        if (!busy_.claim(busy_slot()))
        {
            ec_ = in_progress_error();
            return h;
        }
        try
        {
            return d.dispatch(env->park(h), env->executor, env->stop_token);
        }
        catch (...)
        {
            busy_.release();
            throw;
        }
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

    // Inside a member, so friendship reaches a private busy_flag().
    op_slot* busy_slot() const noexcept
    {
        auto const& d = *static_cast<Derived const*>(this);
        if constexpr (requires { d.busy_flag(); })
            return d.busy_flag();
        else
            return nullptr;
    }

public:
    mutable std::error_code ec_;
    op_busy busy_;

    bool await_ready() const noexcept
    {
        // A pre-set ec_ means the initiator failed before dispatch
        // (e.g. auto-open); complete immediately with that error.
        return static_cast<bool>(ec_);
    }

    [[nodiscard]] capy::results<> await_resume() const noexcept
    {
        busy_.release();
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
        auto const& d = *static_cast<Derived const*>(this);
        if (!busy_.claim(busy_slot()))
        {
            ec_ = in_progress_error();
            return h;
        }
        try
        {
            return d.dispatch(env->park(h), env->executor, env->stop_token);
        }
        catch (...)
        {
            busy_.release();
            throw;
        }
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_DETAIL_OP_BASE_HPP
