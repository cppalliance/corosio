//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "benchmarks.hpp"

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include <boost/corosio/native/native_socket_option.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/async_waker.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/io/write.hpp>

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "../common/must.hpp"
#include "../common/native_includes.hpp"

namespace corosio = boost::corosio;
namespace capy    = boost::capy;

namespace corosio_bench {
namespace {

template<auto Backend>
capy::task<>
echo_server(corosio::native_tcp_socket<Backend>& sock)
{
    char buf[64];
    for (;;)
    {
        auto [rec, rn] = co_await sock.read_some(capy::mutable_buffer(buf, 64));
        if (rec)
            co_return;
        auto [wec, wn] =
            co_await capy::write(sock, capy::const_buffer(buf, rn));
        if (wec)
            co_return;
    }
}

// Completion latch: N children arrive, the last one wakes the single
// waiting parent. The waker's wake() is safe from any thread; today
// every arrival happens on the one ioc.run() thread. Construct a
// fresh latch per lap so a wakeup can never leak across rounds. A
// future multi-threaded variant needs the parent to wait on a strand
// (async_waker requires serialized resumption).
struct fan_out_latch
{
    std::atomic<int> remaining;
    capy::async_waker done;

    explicit fan_out_latch(int n) : remaining(n) {}

    void arrive()
    {
        if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            done.wake();
    }
};

template<auto Backend>
capy::task<>
sub_request(corosio::native_tcp_socket<Backend>& client, fan_out_latch& latch)
{
    char send_buf[64] = {};
    char recv_buf[64];

    auto [wec, wn] =
        co_await capy::write(client, capy::const_buffer(send_buf, 64));
    if (wec)
    {
        latch.arrive();
        co_return;
    }

    [[maybe_unused]] auto [rec, rn] =
        co_await capy::read(client, capy::mutable_buffer(recv_buf, 64));
    latch.arrive();
}

// Parent spawns N sub-requests, waits for all N to complete, then repeats
template<auto Backend>
void
bench_fork_join(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int fan_out               = static_cast<int>(state.range(0));
    state.counters["fan_out"] = fan_out;

    corosio::native_io_context<Backend> ioc;

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(fan_out);
    servers.reserve(fan_out);

    for (int i = 0; i < fan_out; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < fan_out; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    auto parent = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch latch{fan_out};
            for (int i = 0; i < fan_out; ++i)
                capy::run_async(ioc.get_executor())(
                    sub_request<Backend>(clients[i], latch));

            [[maybe_unused]] auto [ec] = co_await latch.done.wait();
        }

        for (auto& c : clients)
            c.close();
        for (auto& s : servers)
            s.close();
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(parent());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

// Two-level fan-out: parent spawns M groups, each group spawns N sub-requests
template<auto Backend>
void
bench_nested(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int groups         = static_cast<int>(state.range(0));
    int subs_per_group = 4;
    int total_subs     = groups * subs_per_group;

    state.counters["groups"]         = groups;
    state.counters["subs_per_group"] = subs_per_group;

    corosio::native_io_context<Backend> ioc;

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(total_subs);
    servers.reserve(total_subs);

    for (int i = 0; i < total_subs; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < total_subs; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    auto group_task = [&](int base_idx, int n,
                          fan_out_latch& groups_latch) -> capy::task<> {
        fan_out_latch subs_latch{n};
        for (int i = 0; i < n; ++i)
            capy::run_async(ioc.get_executor())(
                sub_request<Backend>(clients[base_idx + i], subs_latch));

        [[maybe_unused]] auto [ec] = co_await subs_latch.done.wait();

        groups_latch.arrive();
    };

    auto parent = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch groups_latch{groups};
            for (int g = 0; g < groups; ++g)
                capy::run_async(ioc.get_executor())(group_task(
                    g * subs_per_group, subs_per_group, groups_latch));

            [[maybe_unused]] auto [ec] = co_await groups_latch.done.wait();
        }

        for (auto& c : clients)
            c.close();
        for (auto& s : servers)
            s.close();
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(parent());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

// P independent parents each fanning out to N sub-requests
template<auto Backend>
void
bench_concurrent_parents(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int num_parents = static_cast<int>(state.range(0));
    int fan_out     = 16;
    int total_subs  = num_parents * fan_out;

    state.counters["num_parents"] = num_parents;
    state.counters["fan_out"]     = fan_out;

    corosio::native_io_context<Backend> ioc;

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(total_subs);
    servers.reserve(total_subs);

    for (int i = 0; i < total_subs; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < total_subs; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    std::atomic<int> parents_done{0};

    auto parent_task = [&](int parent_idx) -> capy::task<> {
        int base = parent_idx * fan_out;

        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch latch{fan_out};
            for (int i = 0; i < fan_out; ++i)
                capy::run_async(ioc.get_executor())(
                    sub_request<Backend>(clients[base + i], latch));

            [[maybe_unused]] auto [ec] = co_await latch.done.wait();
        }

        if (parents_done.fetch_add(1, std::memory_order_acq_rel) ==
            num_parents - 1)
        {
            for (auto& c : clients)
                c.close();
            for (auto& s : servers)
                s.close();
        }
    };

    perf::stopwatch sw;

    for (int p = 0; p < num_parents; ++p)
        capy::run_async(ioc.get_executor())(parent_task(p));

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

template<auto Backend>
void
bench_fork_join_lockless(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int fan_out               = static_cast<int>(state.range(0));
    state.counters["fan_out"] = fan_out;

    corosio::io_context_options opts;
    opts.locking = corosio::locking_mode::unsafe;
    corosio::native_io_context<Backend> ioc(opts, 1);

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(fan_out);
    servers.reserve(fan_out);

    for (int i = 0; i < fan_out; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < fan_out; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    auto parent = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch latch{fan_out};
            for (int i = 0; i < fan_out; ++i)
                capy::run_async(ioc.get_executor())(
                    sub_request<Backend>(clients[i], latch));

            [[maybe_unused]] auto [ec] = co_await latch.done.wait();
        }

        for (auto& c : clients)
            c.close();
        for (auto& s : servers)
            s.close();
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(parent());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

template<auto Backend>
void
bench_nested_lockless(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int groups         = static_cast<int>(state.range(0));
    int subs_per_group = 4;
    int total_subs     = groups * subs_per_group;

    state.counters["groups"]         = groups;
    state.counters["subs_per_group"] = subs_per_group;

    corosio::io_context_options opts;
    opts.locking = corosio::locking_mode::unsafe;
    corosio::native_io_context<Backend> ioc(opts, 1);

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(total_subs);
    servers.reserve(total_subs);

    for (int i = 0; i < total_subs; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < total_subs; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    auto group_task = [&](int base_idx, int n,
                          fan_out_latch& groups_latch) -> capy::task<> {
        fan_out_latch subs_latch{n};
        for (int i = 0; i < n; ++i)
            capy::run_async(ioc.get_executor())(
                sub_request<Backend>(clients[base_idx + i], subs_latch));

        [[maybe_unused]] auto [ec] = co_await subs_latch.done.wait();

        groups_latch.arrive();
    };

    auto parent = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch groups_latch{groups};
            for (int g = 0; g < groups; ++g)
                capy::run_async(ioc.get_executor())(group_task(
                    g * subs_per_group, subs_per_group, groups_latch));

            [[maybe_unused]] auto [ec] = co_await groups_latch.done.wait();
        }

        for (auto& c : clients)
            c.close();
        for (auto& s : servers)
            s.close();
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(parent());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

template<auto Backend>
void
bench_concurrent_parents_lockless(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int num_parents = static_cast<int>(state.range(0));
    int fan_out     = 16;
    int total_subs  = num_parents * fan_out;

    state.counters["num_parents"] = num_parents;
    state.counters["fan_out"]     = fan_out;

    corosio::io_context_options opts;
    opts.locking = corosio::locking_mode::unsafe;
    corosio::native_io_context<Backend> ioc(opts, 1);

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(total_subs);
    servers.reserve(total_subs);

    for (int i = 0; i < total_subs; ++i)
    {
        auto [c, s] = bench::must(
            corosio::test::make_socket_pair<
                socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));
        bench::must_ok(
            c.set_option(corosio::native_socket_option::no_delay(true)));
        bench::must_ok(
            s.set_option(corosio::native_socket_option::no_delay(true)));
        clients.push_back(std::move(c));
        servers.push_back(std::move(s));
    }

    for (int i = 0; i < total_subs; ++i)
        capy::run_async(ioc.get_executor())(echo_server<Backend>(servers[i]));

    std::atomic<int> parents_done{0};

    auto parent_task = [&](int parent_idx) -> capy::task<> {
        int base = parent_idx * fan_out;

        while (state.running())
        {
            auto lp = state.lap();

            fan_out_latch latch{fan_out};
            for (int i = 0; i < fan_out; ++i)
                capy::run_async(ioc.get_executor())(
                    sub_request<Backend>(clients[base + i], latch));

            [[maybe_unused]] auto [ec] = co_await latch.done.wait();
        }

        if (parents_done.fetch_add(1, std::memory_order_acq_rel) ==
            num_parents - 1)
        {
            for (auto& c : clients)
                c.close();
            for (auto& s : servers)
                s.close();
        }
    };

    perf::stopwatch sw;

    for (int p = 0; p < num_parents; ++p)
        capy::run_async(ioc.get_executor())(parent_task(p));

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
}

} // anonymous namespace

template<auto Backend>
bench::benchmark_suite
make_fan_out_suite()
{
    using F = bench::bench_flags;
    return bench::benchmark_suite("fan_out", F::needs_conntrack_drain)
        .category_description(
            "Fan-out/fan-in coroutine coordination: a parent starts "
            "concurrent sub-requests against echo servers and awaits their "
            "completion via a shared latch.")
        .add("fork_join", bench_fork_join<Backend>)
        .describe(
            "One parent starts N sub-requests to echo servers and waits "
            "for all to finish before repeating; N is the fan-out width.")
        .args({1, 4, 16, 64})
        .add("fork_join_lockless", bench_fork_join_lockless<Backend>)
        .describe(
            "Same as fork_join, with the context in single-threaded "
            "lockless mode; N is the fan-out width.")
        .args({1, 4, 16, 64})
        .add("nested", bench_nested<Backend>)
        .describe(
            "Two-level fan-out: the parent starts N groups of 4 "
            "sub-requests each, each group awaited via its own latch; N "
            "is the number of groups.")
        .args({4, 16})
        .add("nested_lockless", bench_nested_lockless<Backend>)
        .describe(
            "Same as nested, with the context in single-threaded lockless "
            "mode; N is the number of groups.")
        .args({4, 16})
        .add("concurrent_parents", bench_concurrent_parents<Backend>)
        .describe(
            "N independent parents each fan out to 16 sub-requests at "
            "once; N is the number of parents.")
        .args({1, 4, 16})
        .add(
            "concurrent_parents_lockless",
            bench_concurrent_parents_lockless<Backend>)
        .describe(
            "Same as concurrent_parents, with the context in "
            "single-threaded lockless mode; N is the number of parents.")
        .args({1, 4, 16});
}

} // namespace corosio_bench

COROSIO_SUITE_INSTANTIATE(corosio_bench::make_fan_out_suite)
