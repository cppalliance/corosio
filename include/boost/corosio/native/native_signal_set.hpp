//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_NATIVE_SIGNAL_SET_HPP
#define BOOST_COROSIO_NATIVE_NATIVE_SIGNAL_SET_HPP

#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/backend.hpp>
#include <boost/corosio/detail/op_base.hpp>

#ifndef BOOST_COROSIO_MRDOCS
#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_SELECT || \
    BOOST_COROSIO_HAS_KQUEUE
#include <boost/corosio/native/detail/posix/posix_signal_service.hpp>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_signals.hpp>
#endif
#endif // !BOOST_COROSIO_MRDOCS

namespace boost::corosio {

/** Waits for a registered signal, calling the backend directly.

    This class template inherits from @ref signal_set. It shadows the
    `wait` operation with a version that calls the backend
    implementation directly. The compiler can then inline through the
    entire call chain.

    Non-async operations (`add`, `remove`, `clear`, `cancel`)
    remain unchanged and dispatch through the compiled library.

    A `native_signal_set` IS-A `signal_set` and can be passed to
    any function expecting `signal_set&`.

    @tparam Backend A backend tag value (e.g., `epoll`).

    @par Thread Safety
    Same as @ref signal_set.

    @see @ref signal_set, @ref epoll_t, @ref iocp_t
*/
template<auto Backend>
class native_signal_set : public signal_set
{
    using backend_type = decltype(Backend);
    using impl_type    = typename backend_type::signal_type;

    impl_type& get_impl() noexcept
    {
        return *static_cast<impl_type*>(h_.get());
    }

    struct native_wait_awaitable
        : detail::value_op_base<native_wait_awaitable, int>
    {
        native_signal_set& self_;

        explicit native_wait_awaitable(native_signal_set& self) noexcept
            : self_(self)
        {
        }

        detail::op_slot* busy_flag() const noexcept
        {
            return self_.busy_flag(detail::op_wait_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().wait(
                std::move(cont), ex, token, &this->ec_, &this->value_);
        }
    };

public:
    /** Construct a native signal set from an execution context.

        @param ctx The execution context that owns this signal set.
    */
    explicit native_signal_set(capy::execution_context& ctx) : signal_set(ctx)
    {
    }

    /** Construct a native signal set with initial signals.

        For the non-throwing form, construct with the context alone,
        then call @ref signal_set::add for each signal.

        @param ctx The execution context that owns this signal set.
        @param signal First signal number to add.
        @param signals Additional signal numbers to add.

        @throws std::system_error on failure.

        @see @ref signal_set::add
    */
    template<std::convertible_to<int>... Signals>
    native_signal_set(
        capy::execution_context& ctx, int signal, Signals... signals)
        : signal_set(ctx, signal, signals...)
    {
    }

    /** Construct a native signal set from an executor.

        @param ex The executor whose context owns the signal set.

        @tparam Ex A type satisfying @ref capy::Executor. Must not
            be `native_signal_set` itself (disables implicit
            conversion from move).
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, native_signal_set>) &&
        capy::Executor<Ex>
    explicit native_signal_set(Ex const& ex) : native_signal_set(ex.context())
    {
    }

    /** Construct a native signal set from an executor with initial signals.

        For the non-throwing form, construct with the executor alone,
        then call @ref signal_set::add for each signal.

        @param ex The executor whose context owns the signal set.
        @param signal First signal number to add.
        @param signals Additional signal numbers to add.

        @tparam Ex A type satisfying @ref capy::Executor.

        @throws std::system_error on failure.

        @see @ref signal_set::add
    */
    template<class Ex, std::convertible_to<int>... Signals>
        requires capy::Executor<Ex>
    native_signal_set(Ex const& ex, int signal, Signals... signals)
        : native_signal_set(ex.context(), signal, signals...)
    {
    }

    /** Move construct.

        @pre No awaitables returned by the source's methods exist.
        @pre The execution context associated with the source must
            outlive this signal set.
    */
    native_signal_set(native_signal_set&&) noexcept = default;

    /** Move assign.

        @pre No awaitables returned by either `*this` or the source's
            methods exist.
        @pre The execution context associated with the source must
            outlive this signal set.
    */
    native_signal_set& operator=(native_signal_set&&) noexcept = default;

    /// Copy construction is disabled; the handle is uniquely owned.
    native_signal_set(native_signal_set const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    native_signal_set& operator=(native_signal_set const&) = delete;

    /** Wait for a signal to be delivered.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref signal_set::wait.

        @return An awaitable yielding `results<int>`.

        This signal set must outlive the returned awaitable.
    */
    [[nodiscard]] auto wait()
    {
        return native_wait_awaitable(*this);
    }
};

} // namespace boost::corosio

#endif
