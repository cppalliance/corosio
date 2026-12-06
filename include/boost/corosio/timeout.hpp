//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TIMEOUT_HPP
#define BOOST_COROSIO_TIMEOUT_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/timeout_awaitable.hpp>
#include <boost/capy/concept/context_awaitable.hpp>

#include <chrono>
#include <type_traits>
#include <utility>

namespace boost::corosio {

/** Race a `results`-returning awaitable against a deadline.

    Starts the awaitable with an interposed stop token and arms a
    timer. If the awaitable finishes first, its result is returned
    as-is (success, error, or exception). If the deadline passes
    first, the awaitable is cancelled and a `results` whose
    `ec` compares equal to `capy::cond::timeout` (with a
    default-initialized payload) is produced.

    Exceptions from the inner awaitable always propagate to the caller.

    @pre The awaiting coroutine's executor must belong to an
        `io_context`. Any other execution context terminates with a
        diagnostic, because silently running without a timer would
        drop the requested timeout.

    @par Cancellation
    If the parent's stop token is activated, the inner awaitable
    is cancelled and its cancellation result is returned. Requesting
    stop from another thread requires a multi-threaded-capable
    `io_context`. A context running in `single_threaded` mode
    (auto-enabled at `concurrency_hint` == 1) does not permit
    cross-thread cancellation.

    @par Example
    @par !example timeout

    @param a The awaitable to race against the deadline.
    @param dur The maximum duration to wait, measured from
        suspension.

    @return An awaitable yielding `results` matching the inner
        awaitable's result type.

    @see @ref delay
*/
template<capy::ContextAwaitable A, typename Rep, typename Period>
    requires detail::is_results_v<
                 std::remove_cvref_t<capy::awaitable_result_t<A>>> &&
    std::is_default_constructible_v<
                 std::remove_cvref_t<capy::awaitable_result_t<A>>>
[[nodiscard]] auto
timeout(A a, std::chrono::duration<Rep, Period> dur)
{
    using namespace std::chrono;
    // Narrow reps wrap if nanoseconds::max() is converted into them;
    // a double comparison clamps safely in both directions.
    using dsec = duration<double>;
    if constexpr (std::is_floating_point_v<Rep>)
    {
        // NaN fails both clamp comparisons and would reach the cast;
        // treat it as an immediate timeout rather than undefined behavior.
        if (dur != dur)
            return detail::timeout_awaitable<A>(
                std::move(a), nanoseconds::zero());
    }
    auto ns = dsec(dur) >= dsec((nanoseconds::max)()) ? (nanoseconds::max)()
        : dsec(dur) <= dsec((nanoseconds::min)())
        ? (nanoseconds::min)()
        : duration_cast<nanoseconds>(dur);
    return detail::timeout_awaitable<A>(std::move(a), ns);
}

/** Race a `results`-returning awaitable against an absolute deadline.

    Behaves as the duration overload with the deadline fixed at
    `tp` instead of measured from suspension.

    @param a The awaitable to race against the deadline.
    @param tp The steady-clock time point at which the awaitable
        is cancelled.

    @return An awaitable yielding `results` matching the inner
        awaitable's result type.

    @see @ref delay
*/
template<capy::ContextAwaitable A>
    requires detail::is_results_v<
                 std::remove_cvref_t<capy::awaitable_result_t<A>>> &&
    std::is_default_constructible_v<
                 std::remove_cvref_t<capy::awaitable_result_t<A>>>
[[nodiscard]] auto
timeout(A a, std::chrono::steady_clock::time_point tp)
{
    return detail::timeout_awaitable<A>(std::move(a), tp);
}

} // namespace boost::corosio

#endif
