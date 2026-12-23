//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// EXPERIMENT ONLY: a server shape the other suites lack. Most connections
// make small requests; a few download large responses on the same context.
// Latency is recorded for the small requests only, so a rule that lets
// bulk transfers hold a thread shows up in their tail.

#include "benchmarks.hpp"

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include <boost/corosio/native/native_socket_option.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/io/write.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <tuple>
#include <vector>

#include "../common/native_includes.hpp"
#include "../common/must.hpp"

namespace corosio = boost::corosio;
namespace capy    = boost::capy;

namespace corosio_bench {
namespace {

constexpr std::size_t small_response = 512;
constexpr std::size_t bulk_response  = 1024 * 1024;
constexpr std::size_t bulk_chunk     = 64 * 1024;
constexpr int small_clients          = 224;
constexpr int bulk_clients           = 32;

template<auto Backend>
capy::task<>
mixed_server(
    corosio::native_tcp_socket<Backend>& sock, std::vector<char> const& body)
{
    for (;;)
    {
        std::uint32_t want = 0;
        auto [ec, n] = co_await capy::read(
            sock, capy::mutable_buffer(&want, sizeof(want)));
        if (ec)
            break;
        // A file server writes a large body a chunk at a time.
        std::size_t sent = 0;
        while (sent < want)
        {
            std::size_t const len = (std::min)(bulk_chunk, want - sent);
            auto [wec, wn] = co_await capy::write(
                sock, capy::const_buffer(body.data(), len));
            if (wec)
                co_return;
            sent += wn;
        }
    }
    std::ignore = sock.shutdown(corosio::tcp_socket::shutdown_send);
}

template<auto Backend>
capy::task<>
small_client(corosio::native_tcp_socket<Backend>& sock, bench::state& state)
{
    std::vector<char> rbuf(small_response);
    std::uint32_t const want = small_response;
    while (state.running())
    {
        auto lp = state.lap();
        auto [ec, n] = co_await capy::write(
            sock, capy::const_buffer(&want, sizeof(want)));
        if (ec)
            co_return;
        auto [rec, rn] = co_await capy::read(
            sock, capy::mutable_buffer(rbuf.data(), rbuf.size()));
        if (rec)
            co_return;
    }
    std::ignore = sock.shutdown(corosio::tcp_socket::shutdown_send);
}

template<auto Backend>
capy::task<>
bulk_client(corosio::native_tcp_socket<Backend>& sock, bench::state& state)
{
    std::vector<char> rbuf(bulk_chunk);
    std::uint32_t const want = bulk_response;
    while (state.running())
    {
        auto [ec, n] = co_await capy::write(
            sock, capy::const_buffer(&want, sizeof(want)));
        if (ec)
            co_return;
        std::size_t got = 0;
        while (got < want)
        {
            auto [rec, rn] = co_await sock.read_some(
                capy::mutable_buffer(rbuf.data(), rbuf.size()));
            if (rec || rn == 0)
                co_return;
            got += rn;
            state.add_bytes(static_cast<std::int64_t>(rn));
        }
    }
    std::ignore = sock.shutdown(corosio::tcp_socket::shutdown_send);
}

template<auto Backend>
void
bench_mixed(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    int num_threads                 = static_cast<int>(state.range(0));
    int const total                 = small_clients + bulk_clients;
    state.counters["threads"]       = num_threads;
    state.counters["small_clients"] = small_clients;
    state.counters["bulk_clients"]  = bulk_clients;

    corosio::native_io_context<Backend> ioc;

    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(total);
    servers.reserve(total);
    for (int i = 0; i < total; ++i)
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

    std::vector<char> const body(bulk_chunk, 'x');
    for (int i = 0; i < total; ++i)
    {
        capy::run_async(ioc.get_executor())(
            mixed_server<Backend>(servers[i], body));
        if (i < bulk_clients)
            capy::run_async(ioc.get_executor())(
                bulk_client<Backend>(clients[i], state));
        else
            capy::run_async(ioc.get_executor())(
                small_client<Backend>(clients[i], state));
    }

    std::thread timer([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    perf::stopwatch sw;
    std::vector<std::thread> threads;
    threads.reserve(num_threads - 1);
    for (int i = 1; i < num_threads; ++i)
        threads.emplace_back([&ioc] { ioc.run(); });
    ioc.run();
    timer.join();
    for (auto& t : threads)
        t.join();
    state.set_elapsed(sw.elapsed_seconds());

    for (auto& s : clients)
        s.close();
    for (auto& s : servers)
        s.close();
}

} // anonymous namespace

template<auto Backend>
bench::benchmark_suite
make_mixed_server_suite()
{
    using F = bench::bench_flags;

    return bench::benchmark_suite("mixed_server", F::needs_conntrack_drain)
        .category_description(
            "224 connections make 512-byte requests while 32 download "
            "1 MiB responses written in 64 KiB chunks, on one context.")
        .add("mixed", bench_mixed<Backend>)
        .describe(
            "Ops and latency are the small requests; bytes are the bulk "
            "downloads. N is the thread count.")
        .args({1, 2, 4, 8});
}

} // namespace corosio_bench

COROSIO_SUITE_INSTANTIATE(corosio_bench::make_mixed_server_suite)
