//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_DISPATCH_CORO_HPP
#define BOOST_COROSIO_DETAIL_DISPATCH_CORO_HPP

#include <boost/corosio/io_context.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <coroutine>
#include <utility>

namespace boost::corosio::detail {

/** Returns a handle for symmetric transfer on I/O completion.

    Returns `c.release_handle()` when the executor's context is running on the
    calling thread, so the awaiter resumes by symmetric transfer.
    Otherwise the executor queues `c` and `noop_coroutine()` is
    returned. An `io_context` executor is dispatched without type
    erasure.

    Callers in coroutine machinery should return the result
    for symmetric transfer. Callers at the scheduler pump
    level should call `.resume()` on the result.

    @note A `dispatch` that throws calls `std::terminate`.

    @param ex The executor to dispatch through.
    @param c The coroutine chain to dispatch.

    @return A handle for symmetric transfer or `std::noop_coroutine()`.
*/
inline std::coroutine_handle<>
dispatch_coro(capy::executor_ref ex, capy::coro_chain&& c) noexcept
{
    // An exception from dispatch would leave the completed operation
    // with nobody to resume or abandon its coroutine.
    // A completion from another context must not resume the awaiter
    // on this thread, so the fast path still asks the executor.
    if (auto const* io_ex = ex.target<io_context::executor_type>())
        return io_ex->dispatch(std::move(c));
    return ex.dispatch(std::move(c));
}

} // namespace boost::corosio::detail

#endif
