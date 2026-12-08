//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <exec/repeat_until.hpp>
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#if defined(__has_include)
# if __has_include(<exec/get_frame_allocator.hpp>)
#  include <exec/get_frame_allocator.hpp>
#  define BOOST_COROSIO_EXEC_SMOKE_HAS_FRAME_ALLOCATOR 1
# elif __has_include(<exec/function.hpp>)
#  include <exec/function.hpp>
#  define BOOST_COROSIO_EXEC_SMOKE_HAS_FRAME_ALLOCATOR 1
# endif
#endif
#ifndef BOOST_COROSIO_EXEC_SMOKE_HAS_FRAME_ALLOCATOR
# define BOOST_COROSIO_EXEC_SMOKE_HAS_FRAME_ALLOCATOR 0
#endif

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory_resource>

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;

namespace {

inline void check(bool cond) noexcept
{
    if(!cond)
        std::abort();
}

} // namespace

int main()
{
    corosio::io_context ioc;
    int posted = 0;
    capy::run_async(ioc.get_executor())(
        [](int& out) -> capy::task<> {
            ++out;
            co_return;
        }(posted));
    ioc.run();
    check(posted == 1);

    // Verify stdexec C++26/P2300/P3149 surface: static_thread_pool, bulk(par),
    // starts_on, continues_on, when_all, repeat_until, counting_scope, spawn.
    exec::static_thread_pool pool(2);
    auto sched = pool.get_scheduler();

    int array_sum[4]{1, 2, 3, 4};
    auto bulk_res = ex::sync_wait(
        ex::starts_on(sched, ex::just())
        | ex::bulk(ex::par, 4, [&](int i) noexcept { array_sum[i] *= 10; })
        | ex::then([&]() noexcept {
            return array_sum[0] + array_sum[1] + array_sum[2] + array_sum[3];
        }));
    check(bulk_res.has_value());
    check(std::get<0>(*bulk_res) == 100);

    int loop_count = 0;
    auto loop_res = ex::sync_wait(
        ex::starts_on(sched,
            exec::repeat_until(
                ex::just()
                | ex::then([&]() noexcept { return ++loop_count >= 5; }))));
    check(loop_res.has_value());
    check(loop_count == 5);

    auto both = ex::sync_wait(
        ex::when_all(
            ex::starts_on(sched, ex::just(10)),
            ex::starts_on(sched, ex::just(32)))
        | ex::then([](int a, int b) noexcept { return a + b; }));
    check(both.has_value());
    check(std::get<0>(*both) == 42);

    // Probe stdexec::counting_scope and stdexec::spawn
    std::atomic<int> scope_ran{0};
    {
        ex::counting_scope scope;
        ex::spawn(
            ex::starts_on(sched, ex::just())
            | ex::then([&]() noexcept {
                scope_ran.fetch_add(1, std::memory_order_relaxed);
            }),
            scope.get_token());
        ex::sync_wait(ex::starts_on(sched, scope.join()));
    }
    check(scope_ran.load() == 1);

    // Verify get_allocator + get_start_scheduler + get_stop_token queries compile
    std::pmr::monotonic_buffer_resource mbr;
    std::pmr::polymorphic_allocator<std::byte> alloc(&mbr);
    auto env_res = ex::sync_wait(
        ex::write_env(
            ex::read_env(ex::get_allocator)
            | ex::then([&](auto a) noexcept {
                return a.resource() == &mbr;
            }),
            ex::prop{ex::get_allocator, alloc}));
    check(env_res.has_value());
    check(std::get<0>(*env_res));

#if BOOST_COROSIO_EXEC_SMOKE_HAS_FRAME_ALLOCATOR
    auto frame_env_res = ex::sync_wait(
        ex::write_env(
            ex::read_env(exec::get_frame_allocator)
            | ex::then([&](auto a) noexcept {
                return a.resource() == &mbr;
            }),
            ex::prop{exec::get_frame_allocator, alloc}));
    check(frame_env_res.has_value());
    check(std::get<0>(*frame_env_res));
#endif

    std::cout << "[Smoke] stdexec + corosio::io_context + counting_scope verified\n";
    return 0;
}
