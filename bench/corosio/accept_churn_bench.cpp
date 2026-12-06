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
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_socket_option.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/io/write.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>
#include <tuple>

#include "../common/must.hpp"
#include "../common/native_includes.hpp"

namespace corosio = boost::corosio;
namespace capy    = boost::capy;

namespace corosio_bench {
namespace {

// Minimal kernel buffers and immediate RST on close to avoid TIME_WAIT
static void
configure_churn_socket(corosio::tcp_socket& s)
{
    bench::must_ok(
        s.set_option(corosio::native_socket_option::send_buffer_size(1024)));
    bench::must_ok(
        s.set_option(corosio::native_socket_option::receive_buffer_size(1024)));
    bench::must_ok(
        s.set_option(corosio::native_socket_option::linger(true, 0)));
}

// Accepted sockets inherit buffer sizes and linger from the listener,
// so the server side of each churn connection needs no per-accept setup
template<class Acceptor>
static void
configure_churn_acceptor(Acceptor& acc)
{
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::send_buffer_size(1024)));
    bench::must_ok(acc.set_option(
        corosio::native_socket_option::receive_buffer_size(1024)));
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::linger(true, 0)));
}

// Single connect/accept/1-byte-exchange/close loop
template<auto Backend>
void
bench_sequential_churn(bench::state& state)
{
    using socket_type   = corosio::native_tcp_socket<Backend>;
    using acceptor_type = corosio::native_tcp_acceptor<Backend>;

    corosio::native_io_context<Backend> ioc;
    acceptor_type acc(ioc);
    std::ignore = acc.open();
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::reuse_address(true)));
    configure_churn_acceptor(acc);

    if (auto ec =
            acc.bind(corosio::endpoint(corosio::ipv4_address::loopback(), 0)))
    {
        std::cerr << "  Bind failed: " << ec.message() << "\n";
        return;
    }
    if (auto ec = acc.listen())
    {
        std::cerr << "  Listen failed: " << ec.message() << "\n";
        return;
    }

    auto ep = acc.local_endpoint();

    auto task = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            socket_type client(ioc);
            socket_type server(ioc);
            if (client.open())
                co_return;
            configure_churn_socket(client);

            capy::run_async(ioc.get_executor())(
                [](socket_type& c, corosio::endpoint ep) -> capy::task<> {
                    [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                }(client, ep));

            auto [aec] = co_await acc.accept(server);
            if (aec)
                co_return;

            char byte = 'X';
            auto [wec, wn] =
                co_await capy::write(client, capy::const_buffer(&byte, 1));
            if (wec)
                co_return;

            char recv = 0;
            auto [rec, rn] =
                co_await capy::read(server, capy::mutable_buffer(&recv, 1));
            if (rec)
                co_return;

            client.close();
            server.close();
        }
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(task());

    std::thread timer([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
        ioc.stop();
    });

    ioc.run();
    timer.join();

    state.set_elapsed(sw.elapsed_seconds());
    acc.close();
}

template<auto Backend>
void
bench_sequential_churn_lockless(bench::state& state)
{
    using socket_type   = corosio::native_tcp_socket<Backend>;
    using acceptor_type = corosio::native_tcp_acceptor<Backend>;

    corosio::io_context_options opts;
    opts.locking = corosio::locking_mode::unsafe;
    corosio::native_io_context<Backend> ioc(opts, 1);
    acceptor_type acc(ioc);
    std::ignore = acc.open();
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::reuse_address(true)));
    configure_churn_acceptor(acc);

    if (auto ec =
            acc.bind(corosio::endpoint(corosio::ipv4_address::loopback(), 0)))
    {
        std::cerr << "  Bind failed: " << ec.message() << "\n";
        return;
    }
    if (auto ec = acc.listen())
    {
        std::cerr << "  Listen failed: " << ec.message() << "\n";
        return;
    }

    auto ep = acc.local_endpoint();

    auto task = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            socket_type client(ioc);
            socket_type server(ioc);
            if (client.open())
                co_return;
            configure_churn_socket(client);

            capy::run_async(ioc.get_executor())(
                [](socket_type& c, corosio::endpoint ep) -> capy::task<> {
                    [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                }(client, ep));

            auto [aec] = co_await acc.accept(server);
            if (aec)
                co_return;

            char byte = 'X';
            auto [wec, wn] =
                co_await capy::write(client, capy::const_buffer(&byte, 1));
            if (wec)
                co_return;

            char recv = 0;
            auto [rec, rn] =
                co_await capy::read(server, capy::mutable_buffer(&recv, 1));
            if (rec)
                co_return;

            client.close();
            server.close();
        }
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(task());

    std::thread timer([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
        ioc.stop();
    });

    ioc.run();
    timer.join();

    state.set_elapsed(sw.elapsed_seconds());
    acc.close();
}

// N independent accept loops on separate listeners
template<auto Backend>
void
bench_concurrent_churn(bench::state& state)
{
    using socket_type   = corosio::native_tcp_socket<Backend>;
    using acceptor_type = corosio::native_tcp_acceptor<Backend>;

    int num_loops               = static_cast<int>(state.range(0));
    state.counters["num_loops"] = num_loops;

    corosio::native_io_context<Backend> ioc;

    std::vector<acceptor_type> acceptors;
    acceptors.reserve(num_loops);
    for (int i = 0; i < num_loops; ++i)
    {
        acceptors.emplace_back(ioc);
        auto& acc   = acceptors.back();
        std::ignore = acc.open();
        bench::must_ok(
            acc.set_option(corosio::native_socket_option::reuse_address(true)));
        configure_churn_acceptor(acc);
        if (auto ec = acc.bind(
                corosio::endpoint(corosio::ipv4_address::loopback(), 0)))
        {
            std::cerr << "  Bind failed: " << ec.message() << "\n";
            return;
        }
        if (auto ec = acc.listen())
        {
            std::cerr << "  Listen failed: " << ec.message() << "\n";
            return;
        }
    }

    auto loop_task = [&](int idx) -> capy::task<> {
        auto& acc = acceptors[idx];
        auto ep   = acc.local_endpoint();

        while (state.running())
        {
            auto lp = state.lap();

            socket_type client(ioc);
            socket_type server(ioc);
            if (client.open())
                co_return;
            configure_churn_socket(client);

            capy::run_async(ioc.get_executor())(
                [](socket_type& c, corosio::endpoint ep) -> capy::task<> {
                    [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                }(client, ep));

            auto [aec] = co_await acc.accept(server);
            if (aec)
                co_return;

            char byte = 'X';
            auto [wec, wn] =
                co_await capy::write(client, capy::const_buffer(&byte, 1));
            if (wec)
                co_return;

            char recv = 0;
            auto [rec, rn] =
                co_await capy::read(server, capy::mutable_buffer(&recv, 1));
            if (rec)
                co_return;

            client.close();
            server.close();
        }
    };

    perf::stopwatch sw;

    for (int i = 0; i < num_loops; ++i)
        capy::run_async(ioc.get_executor())(loop_task(i));

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
        ioc.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
    for (auto& a : acceptors)
        a.close();
}

// Burst N connects then accept all
template<auto Backend>
void
bench_burst_churn(bench::state& state)
{
    using socket_type   = corosio::native_tcp_socket<Backend>;
    using acceptor_type = corosio::native_tcp_acceptor<Backend>;

    int burst_size               = static_cast<int>(state.range(0));
    state.counters["burst_size"] = burst_size;

    corosio::native_io_context<Backend> ioc;
    acceptor_type acc(ioc);
    std::ignore = acc.open();
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::reuse_address(true)));
    configure_churn_acceptor(acc);

    if (auto ec =
            acc.bind(corosio::endpoint(corosio::ipv4_address::loopback(), 0)))
    {
        std::cerr << "  Bind failed: " << ec.message() << "\n";
        return;
    }
    if (auto ec = acc.listen())
    {
        std::cerr << "  Listen failed: " << ec.message() << "\n";
        return;
    }

    auto ep = acc.local_endpoint();

    auto task = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            std::vector<socket_type> clients;
            std::vector<socket_type> servers;
            clients.reserve(burst_size);
            servers.reserve(burst_size);

            for (int i = 0; i < burst_size; ++i)
            {
                clients.emplace_back(ioc);
                if (clients.back().open())
                    co_return;
                configure_churn_socket(clients.back());
                capy::run_async(ioc.get_executor())(
                    [](socket_type& c, corosio::endpoint ep) -> capy::task<> {
                        [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                    }(clients.back(), ep));
            }

            for (int i = 0; i < burst_size; ++i)
            {
                servers.emplace_back(ioc);
                auto [aec] = co_await acc.accept(servers.back());
                if (aec)
                    co_return;
            }

            for (auto& c : clients)
                c.close();
            for (auto& s : servers)
                s.close();
        }
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(task());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
        ioc.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
    acc.close();
}

template<auto Backend>
void
bench_burst_churn_lockless(bench::state& state)
{
    using socket_type   = corosio::native_tcp_socket<Backend>;
    using acceptor_type = corosio::native_tcp_acceptor<Backend>;

    int burst_size               = static_cast<int>(state.range(0));
    state.counters["burst_size"] = burst_size;

    corosio::io_context_options opts;
    opts.locking = corosio::locking_mode::unsafe;
    corosio::native_io_context<Backend> ioc(opts, 1);
    acceptor_type acc(ioc);
    std::ignore = acc.open();
    bench::must_ok(
        acc.set_option(corosio::native_socket_option::reuse_address(true)));
    configure_churn_acceptor(acc);

    if (auto ec =
            acc.bind(corosio::endpoint(corosio::ipv4_address::loopback(), 0)))
    {
        std::cerr << "  Bind failed: " << ec.message() << "\n";
        return;
    }
    if (auto ec = acc.listen())
    {
        std::cerr << "  Listen failed: " << ec.message() << "\n";
        return;
    }

    auto ep = acc.local_endpoint();

    auto task = [&]() -> capy::task<> {
        while (state.running())
        {
            auto lp = state.lap();

            std::vector<socket_type> clients;
            std::vector<socket_type> servers;
            clients.reserve(burst_size);
            servers.reserve(burst_size);

            for (int i = 0; i < burst_size; ++i)
            {
                clients.emplace_back(ioc);
                if (clients.back().open())
                    co_return;
                configure_churn_socket(clients.back());
                capy::run_async(ioc.get_executor())(
                    [](socket_type& c, corosio::endpoint ep) -> capy::task<> {
                        [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                    }(clients.back(), ep));
            }

            for (int i = 0; i < burst_size; ++i)
            {
                servers.emplace_back(ioc);
                auto [aec] = co_await acc.accept(servers.back());
                if (aec)
                    co_return;
            }

            for (auto& c : clients)
                c.close();
            for (auto& s : servers)
                s.close();
        }
    };

    perf::stopwatch sw;

    capy::run_async(ioc.get_executor())(task());

    std::thread stopper([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
        ioc.stop();
    });

    ioc.run();
    stopper.join();

    state.set_elapsed(sw.elapsed_seconds());
    acc.close();
}

} // anonymous namespace

template<auto Backend>
bench::benchmark_suite
make_accept_churn_suite()
{
    using F = bench::bench_flags;
    return bench::benchmark_suite("accept_churn", F::needs_conntrack_drain)
        .category_description(
            "Rate of setting up and tearing down short-lived TCP "
            "connections: connect, accept, close.")
        .add("sequential", bench_sequential_churn<Backend>)
        .describe(
            "Single connect/accept/close loop with a one-way one-byte "
            "transfer (client writes, server reads) per connection, one "
            "connection at a time.")
        .add("sequential_lockless", bench_sequential_churn_lockless<Backend>)
        .describe(
            "Same as sequential, with the context in single-threaded "
            "lockless mode.")
        .add("concurrent", bench_concurrent_churn<Backend>)
        .describe(
            "N independent accept loops run on separate listeners at once, "
            "each doing a one-way one-byte transfer (client writes, server "
            "reads) per connection; N is the number of loops.")
        .args({1, 4, 16})
        .add("burst", bench_burst_churn<Backend>)
        .describe(
            "N connects are fired at once, then all N are accepted before "
            "closing; N is the burst size.")
        .args({10, 100})
        .add("burst_lockless", bench_burst_churn_lockless<Backend>)
        .describe(
            "Same as burst, with the context in single-threaded lockless "
            "mode; N is the burst size.")
        .args({10, 100});
}

} // namespace corosio_bench

COROSIO_SUITE_INSTANTIATE(corosio_bench::make_accept_churn_suite)
