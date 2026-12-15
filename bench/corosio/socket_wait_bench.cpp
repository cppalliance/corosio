//
// Copyright (c) 2026 Mohammad Nejati
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "benchmarks.hpp"

#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/native/native_socket_option.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_udp_socket.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <tuple>
#include <vector>

#include "../common/must.hpp"
#include "../common/native_includes.hpp"
#include "../common/native_io.hpp"

namespace corosio = boost::corosio;
namespace capy    = boost::capy;

// These benchmarks stand in for a C library that owns a non-blocking
// socket (the libpq, libssh2 and c-ares shape): the library transfers
// the bytes itself on the native handle, and corosio only waits.

namespace corosio_bench {
namespace {

template<class Socket>
bench::native_socket
native(Socket& sock)
{
    return static_cast<bench::native_socket>(sock.native_handle());
}

// Tell the echo side that no more messages follow: its next receive
// returns zero.
template<auto Backend>
void
finish(corosio::native_tcp_socket<Backend>& sock)
{
    std::ignore = sock.shutdown(corosio::tcp_socket::shutdown_send);
}

template<auto Backend>
void
finish(corosio::native_udp_socket<Backend>& sock)
{
    bench::native_send_message(native(sock), "", 0);
}

template<class Socket>
capy::task<>
echo_task(Socket& sock, std::size_t message_size)
{
    std::vector<char> buf(message_size);
    auto const fd = native(sock);

    for (;;)
    {
        auto [ec] = co_await sock.wait(corosio::wait_type::read);
        if (ec)
            co_return;

        auto n = bench::native_recv(fd, buf.data(), buf.size());
        if (n == bench::would_block)
            continue;
        if (n == 0)
            co_return;
        bench::native_send_message(fd, buf.data(), static_cast<std::size_t>(n));
    }
}

template<class Socket, class AtEnd>
capy::task<>
pingpong_task(
    Socket& sock, std::size_t message_size, bench::state& state, AtEnd at_end)
{
    std::vector<char> out(message_size, 'P');
    std::vector<char> in(message_size);
    auto const fd = native(sock);

    while (state.running())
    {
        auto lp = state.lap();

        bench::native_send_message(fd, out.data(), out.size());

        for (std::size_t got = 0; got < in.size();)
        {
            auto [ec] = co_await sock.wait(corosio::wait_type::read);
            if (ec)
                co_return;

            auto n = bench::native_recv(fd, in.data() + got, in.size() - got);
            if (n == bench::would_block)
                continue;
            if (n == 0)
                co_return;
            got += static_cast<std::size_t>(n);
        }
    }

    finish(sock);
    at_end();
}

template<class Socket>
capy::task<>
idle_task(Socket& sock)
{
    std::ignore = co_await sock.wait(corosio::wait_type::read);
}

template<auto Backend>
corosio::native_udp_socket<Backend>
make_udp_socket(corosio::native_io_context<Backend>& ioc)
{
    corosio::native_udp_socket<Backend> sock(ioc);
    bench::must_ok(sock.open());
    bench::must_ok(
        sock.bind(corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
    bench::set_non_blocking(native(sock));
    return sock;
}

template<class Run>
void
run_for_duration(bench::state& state, Run run)
{
    std::thread timer([&]() {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(state.duration()));
        state.stop();
    });

    perf::stopwatch sw;
    run();
    timer.join();

    state.set_elapsed(sw.elapsed_seconds());
}

template<auto Backend>
void
bench_tcp_pingpong(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    auto message_size              = static_cast<std::size_t>(state.range(0));
    state.counters["message_size"] = static_cast<double>(message_size);

    corosio::native_io_context<Backend> ioc;
    auto [client, server] = bench::must(
        corosio::test::make_socket_pair<
            socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));

    bench::must_ok(
        client.set_option(corosio::native_socket_option::no_delay(true)));
    bench::must_ok(
        server.set_option(corosio::native_socket_option::no_delay(true)));
    bench::set_non_blocking(native(client));
    bench::set_non_blocking(native(server));

    capy::run_async(ioc.get_executor())(echo_task(server, message_size));
    capy::run_async(ioc.get_executor())(
        pingpong_task(client, message_size, state, [] {}));

    run_for_duration(state, [&] { ioc.run(); });

    client.close();
    server.close();
}

template<auto Backend>
void
run_udp_pingpong(
    bench::state& state, std::size_t message_size, std::size_t idle_count)
{
    using socket_type = corosio::native_udp_socket<Backend>;

    corosio::native_io_context<Backend> ioc;
    auto client = make_udp_socket(ioc);
    auto server = make_udp_socket(ioc);
    bench::native_connect_loopback(
        native(client), server.local_endpoint().port());
    bench::native_connect_loopback(
        native(server), client.local_endpoint().port());

    std::vector<socket_type> idle;
    idle.reserve(idle_count);
    for (std::size_t i = 0; i < idle_count; ++i)
        idle.push_back(make_udp_socket(ioc));

    for (auto& sock : idle)
        capy::run_async(ioc.get_executor())(idle_task(sock));
    capy::run_async(ioc.get_executor())(echo_task(server, message_size));
    capy::run_async(ioc.get_executor())(
        pingpong_task(client, message_size, state, [&] {
            for (auto& sock : idle)
                sock.cancel();
        }));

    run_for_duration(state, [&] { ioc.run(); });

    client.close();
    server.close();
    for (auto& sock : idle)
        sock.close();
}

template<auto Backend>
void
bench_udp_pingpong(bench::state& state)
{
    auto message_size              = static_cast<std::size_t>(state.range(0));
    state.counters["message_size"] = static_cast<double>(message_size);

    run_udp_pingpong<Backend>(state, message_size, 0);
}

template<auto Backend>
void
bench_udp_pingpong_idle(bench::state& state)
{
    auto idle_count              = static_cast<std::size_t>(state.range(0));
    state.counters["idle_count"] = static_cast<double>(idle_count);

    run_udp_pingpong<Backend>(state, 64, idle_count);
}

template<auto Backend>
void
bench_udp_concurrent(bench::state& state)
{
    using socket_type = corosio::native_udp_socket<Backend>;

    auto pair_count              = static_cast<std::size_t>(state.range(0));
    state.counters["pair_count"] = static_cast<double>(pair_count);

    corosio::native_io_context<Backend> ioc;
    std::vector<socket_type> clients;
    std::vector<socket_type> servers;
    clients.reserve(pair_count);
    servers.reserve(pair_count);
    for (std::size_t i = 0; i < pair_count; ++i)
    {
        clients.push_back(make_udp_socket(ioc));
        servers.push_back(make_udp_socket(ioc));
        bench::native_connect_loopback(
            native(clients[i]), servers[i].local_endpoint().port());
        bench::native_connect_loopback(
            native(servers[i]), clients[i].local_endpoint().port());
    }

    for (std::size_t i = 0; i < pair_count; ++i)
    {
        capy::run_async(ioc.get_executor())(echo_task(servers[i], 64));
        capy::run_async(ioc.get_executor())(
            pingpong_task(clients[i], 64, state, [] {}));
    }

    run_for_duration(state, [&] { ioc.run(); });

    for (auto& sock : clients)
        sock.close();
    for (auto& sock : servers)
        sock.close();
}

template<auto Backend>
void
bench_udp_query(bench::state& state)
{
    using socket_type = corosio::native_udp_socket<Backend>;

    corosio::native_io_context<Backend> ioc;
    auto server     = make_udp_socket(ioc);
    auto const port = server.local_endpoint().port();

    auto serve_task = [&]() -> capy::task<> {
        char buf[64];
        auto const fd = native(server);
        for (;;)
        {
            auto [ec] = co_await server.wait(corosio::wait_type::read);
            if (ec)
                co_return;
            bench::native_echo_datagram(fd, buf, sizeof(buf));
        }
    };

    auto query_task = [&]() -> capy::task<> {
        char const out[64] = {};
        char in[64];
        bool failed = false;
        while (state.running() && !failed)
        {
            auto lp = state.lap();

            socket_type sock(ioc);
            bench::must_ok(sock.open());
            auto const fd = native(sock);
            bench::set_non_blocking(fd);
            bench::native_connect_loopback(fd, port);
            bench::native_send_message(fd, out, sizeof(out));

            for (;;)
            {
                auto [ec] = co_await sock.wait(corosio::wait_type::read);
                if (ec)
                {
                    failed = true;
                    break;
                }
                if (bench::native_recv(fd, in, sizeof(in)) !=
                    bench::would_block)
                    break;
            }
        }
        server.cancel();
    };

    capy::run_async(ioc.get_executor())(serve_task());
    capy::run_async(ioc.get_executor())(query_task());

    run_for_duration(state, [&] { ioc.run(); });

    server.close();
}

template<auto Backend>
void
bench_tcp_stream(bench::state& state)
{
    using socket_type = corosio::native_tcp_socket<Backend>;

    auto chunk_size              = static_cast<std::size_t>(state.range(0));
    state.counters["chunk_size"] = static_cast<double>(chunk_size);

    corosio::native_io_context<Backend> ioc;
    auto [writer, reader] = bench::must(
        corosio::test::make_socket_pair<
            socket_type, corosio::native_tcp_acceptor<Backend>>(ioc));

    bench::must_ok(
        writer.set_option(corosio::native_socket_option::no_delay(true)));
    bench::must_ok(
        reader.set_option(corosio::native_socket_option::no_delay(true)));
    bench::set_non_blocking(native(writer));
    bench::set_non_blocking(native(reader));

    std::vector<char> write_buf(chunk_size, 'x');
    std::vector<char> read_buf(chunk_size);

    std::int64_t total_bytes = 0;

    auto write_task = [&]() -> capy::task<> {
        auto const fd = native(writer);
        while (state.running())
        {
            auto [ec] = co_await writer.wait(corosio::wait_type::write);
            if (ec)
                break;
            bench::native_send(fd, write_buf.data(), chunk_size);
        }
        std::ignore = writer.shutdown(corosio::tcp_socket::shutdown_send);
    };

    auto read_task = [&]() -> capy::task<> {
        auto const fd = native(reader);
        for (;;)
        {
            auto [ec] = co_await reader.wait(corosio::wait_type::read);
            if (ec)
                co_return;

            auto n = bench::native_recv(fd, read_buf.data(), read_buf.size());
            if (n == bench::would_block)
                continue;
            if (n == 0)
                co_return;
            total_bytes += n;
        }
    };

    capy::run_async(ioc.get_executor())(write_task());
    capy::run_async(ioc.get_executor())(read_task());

    run_for_duration(state, [&] { ioc.run(); });

    state.add_bytes(total_bytes);
    writer.close();
    reader.close();
}

} // anonymous namespace

template<auto Backend>
bench::benchmark_suite
make_socket_wait_suite()
{
    return bench::benchmark_suite("socket_wait")
        .category_description(
            "Readiness waits as a C library that owns its socket uses "
            "them: the library transfers the bytes itself on the native "
            "handle, non-blocking, and only waits through wait().")
        .add("tcp_pingpong", bench_tcp_pingpong<Backend>)
        .describe(
            "One TCP connection ping-pongs a message; each side waits "
            "until readable, then receives natively. N is the message "
            "size in bytes.")
        .args({64})
        .add("udp_pingpong", bench_udp_pingpong<Backend>)
        .describe(
            "Two UDP sockets ping-pong a datagram; each side waits until "
            "readable, then receives natively. N is the datagram size in "
            "bytes.")
        .args({64})
        .add("udp_pingpong_idle", bench_udp_pingpong_idle<Backend>)
        .describe(
            "Same as udp_pingpong with 64-byte datagrams, while N other "
            "UDP sockets wait to become readable and never do.")
        .args({512})
        .add("udp_concurrent", bench_udp_concurrent<Backend>)
        .describe(
            "N pairs of UDP sockets ping-pong 64-byte datagrams at once, "
            "so 2N sockets take turns waiting.")
        .args({128})
        .add("udp_query", bench_udp_query<Backend>)
        .describe(
            "A new UDP socket for every exchange, as a resolver library "
            "opens one per query: open, send natively, wait until "
            "readable, receive natively, close.")
        .add("tcp_stream", bench_tcp_stream<Backend>)
        .describe(
            "One side waits until writable before each chunk it sends, the "
            "other waits until readable before each receive, as a library "
            "driven by readiness callbacks does. N is the chunk size in "
            "bytes.")
        .args({1024});
}

} // namespace corosio_bench

COROSIO_SUITE_INSTANTIATE(corosio_bench::make_socket_wait_suite)
