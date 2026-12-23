//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Objects whose operations each produce a whole unit -- a connection, a
// datagram, a lookup -- allow any number of those operations in flight.
// A datagram socket's sends and receives of one direction are carried
// out in the order they started; each accept takes its own connection,
// and each resolve gets its own result.

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/detail/platform.hpp>

#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>

#if BOOST_COROSIO_POSIX
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_datagram_socket.hpp>
#endif

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include "context.hpp"
#include "must.hpp"
#include "temp_path.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

namespace concurrent_message_ops_detail {

struct result
{
    int resumed = 0;
    std::error_code ec;
    std::size_t n = 0;
    char byte     = 0;
};

// A bound receiver and an open sender on loopback.
struct udp_pair
{
    udp_socket rx;
    udp_socket tx;
    endpoint to_rx;

    explicit udp_pair(io_context& ioc) : rx(ioc), tx(ioc)
    {
        BOOST_TEST(!rx.open());
        BOOST_TEST(!rx.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!tx.open());
        to_rx = endpoint(ipv4_address::loopback(), rx.local_endpoint().port());
    }
};

inline capy::task<>
receive(udp_socket& s, result& r)
{
    endpoint source;
    auto [ec, n] =
        co_await s.recv_from(capy::mutable_buffer(&r.byte, 1), source);
    ++r.resumed;
    r.ec = ec;
    r.n  = n;
}

inline capy::task<>
receive_connectionless(udp_socket& s, result& r)
{
    auto [ec, n] = co_await s.recv(capy::mutable_buffer(&r.byte, 1));
    ++r.resumed;
    r.ec = ec;
    r.n  = n;
}

} // namespace concurrent_message_ops_detail

template<auto Backend>
struct concurrent_message_ops_test
{
    using result = concurrent_message_ops_detail::result;
    using pair   = concurrent_message_ops_detail::udp_pair;

    static constexpr auto safety = std::chrono::seconds(5);

    static capy::task<> send_bytes(pair& p, char const* bytes, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            auto [ec, n] = co_await p.tx.send_to(
                capy::const_buffer(bytes + i, 1), p.to_rx);
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 1u);
        }
    }

    // Receives started together take the datagrams in the order they
    // started, whichever overload started them. The datagrams may all
    // arrive before the receivers learn of any.
    void testReceivesInOrder()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        pair p(ioc);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<result, 3> r;
            capy::run_async(ex)(
                concurrent_message_ops_detail::receive(p.rx, r[0]));
            capy::run_async(ex)(
                concurrent_message_ops_detail::receive_connectionless(
                    p.rx, r[1]));
            capy::run_async(ex)(
                concurrent_message_ops_detail::receive(p.rx, r[2]));
            capy::run_async(ex)(send_bytes(p, "123", 3));
            ioc.run_for(safety);

            char const expected[] = "123";
            for (std::size_t i = 0; i < r.size(); ++i)
            {
                BOOST_TEST_EQ(r[i].resumed, 1);
                BOOST_TEST(!r[i].ec);
                BOOST_TEST_EQ(r[i].n, 1u);
                BOOST_TEST_EQ(r[i].byte, expected[i]);
            }

            ioc.restart();
        }
    }

    // Many callers reply through one socket at once, as handlers of a
    // server do. Each send completes and each datagram arrives once.
    void testSendsFromManyCallers()
    {
        constexpr int count = 64;
        std::array<char, count> payload;
        for (int i = 0; i < count; ++i)
            payload[i] = static_cast<char>(i);

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        pair p(ioc);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<int, count> sent{};
            std::array<int, count> seen{};
            for (int i = 0; i < count; ++i)
                capy::run_async(ex)(
                    [](pair& p_, char const* b, int& ok) -> capy::task<> {
                        auto [ec, n] = co_await p_.tx.send_to(
                            capy::const_buffer(b, 1), p_.to_rx);
                        if (!ec && n == 1)
                            ++ok;
                    }(p, &payload[i], sent[i]));
            capy::run_async(ex)(
                [](pair& p_, std::array<int, count>& s) -> capy::task<> {
                    for (int i = 0; i < count; ++i)
                    {
                        char b = 0;
                        endpoint source;
                        auto [ec, n] = co_await p_.rx.recv_from(
                            capy::mutable_buffer(&b, 1), source);
                        if (ec)
                            co_return;
                        ++s[static_cast<unsigned char>(b) % count];
                    }
                }(p, seen));
            ioc.run_for(safety);

            for (int i = 0; i < count; ++i)
            {
                BOOST_TEST_EQ(sent[i], 1);
                BOOST_TEST_EQ(seen[i], 1);
            }

            ioc.restart();
        }
    }

    // A stop on one of several pending receives completes it alone and
    // at once; the others keep their order.
    void testStopOneOfThree()
    {
        std::array<result, 3> r;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        pair p(ioc);

        std::stop_source stop_b;
        capy::run_async(ex)(concurrent_message_ops_detail::receive(p.rx, r[0]));
        capy::run_async(ex, stop_b.get_token())(
            concurrent_message_ops_detail::receive(p.rx, r[1]));
        capy::run_async(ex)(concurrent_message_ops_detail::receive(p.rx, r[2]));
        capy::run_async(ex)(
            [](std::stop_source& s, pair& p_, result& b) -> capy::task<> {
                s.request_stop();
                // B's completion is not delayed until a datagram arrives.
                while (b.resumed == 0)
                    std::ignore = co_await p_.rx.wait(wait_type::write);
                co_await send_bytes(p_, "AC", 2);
            }(stop_b, p, r[1]));
        ioc.run_for(safety);

        BOOST_TEST_EQ(r[1].resumed, 1);
        BOOST_TEST(r[1].ec == capy::cond::canceled);
        BOOST_TEST_EQ(r[0].resumed, 1);
        BOOST_TEST(!r[0].ec);
        BOOST_TEST_EQ(r[0].byte, 'A');
        BOOST_TEST_EQ(r[2].resumed, 1);
        BOOST_TEST(!r[2].ec);
        BOOST_TEST_EQ(r[2].byte, 'C');
    }

    // cancel() completes every pending receive, and the socket keeps
    // working afterwards.
    void testCancelCompletesAll()
    {
        std::array<result, 3> r;
        result after;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        pair p(ioc);

        for (auto& x : r)
            capy::run_async(ex)(
                concurrent_message_ops_detail::receive(p.rx, x));
        capy::run_async(ex)(
            [](auto ex_, pair& p_, std::array<result, 3>& rs,
               result& a) -> capy::task<> {
                p_.rx.cancel();
                for (auto& x : rs)
                    while (x.resumed == 0)
                        std::ignore = co_await p_.rx.wait(wait_type::write);
                capy::run_async(ex_)(
                    concurrent_message_ops_detail::receive(p_.rx, a));
                co_await send_bytes(p_, "z", 1);
            }(ex, p, r, after));
        ioc.run_for(safety);

        for (auto& x : r)
        {
            BOOST_TEST_EQ(x.resumed, 1);
            BOOST_TEST(x.ec == capy::cond::canceled);
        }
        BOOST_TEST_EQ(after.resumed, 1);
        BOOST_TEST(!after.ec);
        BOOST_TEST_EQ(after.byte, 'z');
    }

    // close() completes every pending receive.
    void testCloseCompletesAll()
    {
        std::array<result, 3> r;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        pair p(ioc);

        for (auto& x : r)
            capy::run_async(ex)(
                concurrent_message_ops_detail::receive(p.rx, x));
        capy::run_async(ex)([](pair& p_) -> capy::task<> {
            p_.rx.close();
            co_return;
        }(p));
        ioc.run_for(safety);

        for (auto& x : r)
        {
            BOOST_TEST_EQ(x.resumed, 1);
            BOOST_TEST(x.ec == capy::cond::canceled);
        }
    }

    // Sends and receives started and completed on several threads at
    // once each finish exactly once.
    void testDatagramsAcrossThreads()
    {
        // Few enough that the receive buffer holds them all.
        constexpr int count   = 128;
        constexpr int threads = 4;
        std::atomic<int> sent{0};
        std::atomic<int> received{0};

        io_context ioc(Backend, threads);
        auto ex = ioc.get_executor();
        pair p(ioc);

        static char const byte = 'x';
        for (int i = 0; i < count; ++i)
        {
            capy::run_async(ex)(
                [](udp_socket& s, std::atomic<int>& got) -> capy::task<> {
                    char b       = 0;
                    auto [ec, n] = co_await s.recv(capy::mutable_buffer(&b, 1));
                    if (!ec && n == 1)
                        ++got;
                }(p.rx, received));
            capy::run_async(ex)(
                [](pair& p_, std::atomic<int>& ok) -> capy::task<> {
                    auto [ec, n] = co_await p_.tx.send_to(
                        capy::const_buffer(&byte, 1), p_.to_rx);
                    if (!ec && n == 1)
                        ++ok;
                }(p, sent));
        }

        std::vector<std::thread> runners;
        for (int i = 0; i < threads; ++i)
            runners.emplace_back([&] { ioc.run_for(safety); });
        for (auto& t : runners)
            t.join();

        BOOST_TEST_EQ(sent.load(), count);
        BOOST_TEST_EQ(received.load(), count);
    }

#if BOOST_COROSIO_POSIX
    static capy::task<> local_receive(local_datagram_socket& s, result& r)
    {
        auto [ec, n] = co_await s.recv(capy::mutable_buffer(&r.byte, 1));
        ++r.resumed;
        r.ec = ec;
        r.n  = n;
    }

    static capy::task<>
    local_send_bytes(local_datagram_socket& s, char const* bytes, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            auto [ec, n] = co_await s.send(capy::const_buffer(bytes + i, 1));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 1u);
        }
    }

    // Receives on a Unix datagram socket take the datagrams in the
    // order they started; a stop completes one alone.
    void testLocalReceives()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        for (int round = 0; round < 2; ++round)
        {
            std::array<result, 3> r;
            std::stop_source stop_b;
            capy::run_async(ex)(local_receive(b, r[0]));
            capy::run_async(ex, stop_b.get_token())(local_receive(b, r[1]));
            capy::run_async(ex)(local_receive(b, r[2]));
            capy::run_async(ex)(
                [](std::stop_source& s,
                   local_datagram_socket& tx) -> capy::task<> {
                    s.request_stop();
                    co_await local_send_bytes(tx, "AC", 2);
                }(stop_b, a));
            ioc.run_for(safety);

            BOOST_TEST_EQ(r[1].resumed, 1);
            BOOST_TEST(r[1].ec == capy::cond::canceled);
            BOOST_TEST_EQ(r[0].byte, 'A');
            BOOST_TEST_EQ(r[2].byte, 'C');
            BOOST_TEST(!r[0].ec);
            BOOST_TEST(!r[2].ec);
            ioc.restart();
        }
    }

    // cancel() and close() complete every pending receive on a Unix
    // datagram socket.
    void testLocalCancelAndCloseReceives()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        for (bool close : {false, true})
        {
            std::array<result, 3> r;
            for (auto& x : r)
                capy::run_async(ex)(local_receive(b, x));
            capy::run_async(ex)(
                [](local_datagram_socket& s, bool c) -> capy::task<> {
                    if (c)
                        s.close();
                    else
                        s.cancel();
                    co_return;
                }(b, close));
            ioc.run_for(safety);
            for (auto& x : r)
            {
                BOOST_TEST_EQ(x.resumed, 1);
                BOOST_TEST(x.ec == capy::cond::canceled);
            }
            ioc.restart();
        }
    }

    // Sends waiting for room can be stopped one at a time, and close()
    // completes the rest.
    void testLocalParkedSendsStopAndClose()
    {
        constexpr int count       = 2000;
        constexpr std::size_t len = 1024;
        std::vector<char> payload(len, 'p');
        std::vector<int> resumed(count, 0);
        std::vector<std::error_code> ecs(count);

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        std::stop_source stop_last;
        for (int i = 0; i < count; ++i)
        {
            auto task = [](local_datagram_socket& s, char const* d,
                           std::error_code& ec_, int& done) -> capy::task<> {
                auto [ec, n] = co_await s.send(capy::const_buffer(d, len));
                ec_          = ec;
                ++done;
            }(a, payload.data(), ecs[i], resumed[i]);
            if (i == count - 1)
                capy::run_async(ex, stop_last.get_token())(std::move(task));
            else
                capy::run_async(ex)(std::move(task));
        }
        capy::run_async(ex)(
            [](std::stop_source& s, local_datagram_socket& tx) -> capy::task<> {
                s.request_stop();
                tx.close();
                co_return;
            }(stop_last, a));
        ioc.run_for(safety);

        int canceled = 0;
        for (int i = 0; i < count; ++i)
        {
            BOOST_TEST_EQ(resumed[i], 1);
            BOOST_TEST(!ecs[i] || ecs[i] == capy::cond::canceled);
            if (ecs[i] == capy::cond::canceled)
                ++canceled;
        }
        BOOST_TEST(ecs[count - 1] == capy::cond::canceled);
        BOOST_TEST(canceled > 1);
    }

    // With no inline budget every result is handed over through a
    // record, on a Unix datagram socket as on UDP.
    void testLocalPostedResults()
    {
        io_context_options opts;
        opts.inline_budget_max = 0;
        io_context ioc(Backend, opts);
        auto ex = ioc.get_executor();
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        capy::run_async(ex)(local_send_bytes(a, "xy", 2));
        ioc.run_for(safety);
        ioc.restart();

        std::array<result, 2> r;
        capy::run_async(ex)(local_receive(b, r[0]));
        capy::run_async(ex)(
            [](local_datagram_socket& s, result& out) -> capy::task<> {
                local_endpoint source;
                auto [ec, n] = co_await s.recv_from(
                    capy::mutable_buffer(&out.byte, 1), source);
                out.ec = ec;
                out.n  = n;
                ++out.resumed;
            }(b, r[1]));
        ioc.run_for(safety);
        BOOST_TEST_EQ(r[0].byte, 'x');
        BOOST_TEST_EQ(r[1].byte, 'y');
        BOOST_TEST(!r[1].ec);
    }

    // On a reliable datagram socket, sends that must wait for room
    // leave in the order they started.
    void testParkedSendsKeepOrder()
    {
        constexpr std::uint32_t count = 2000;
        constexpr std::size_t size    = 1024;
        std::vector<std::array<char, size>> payload(count);
        for (std::uint32_t i = 0; i < count; ++i)
            std::memcpy(payload[i].data(), &i, sizeof(i));

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::uint32_t sent     = 0;
            std::uint32_t received = 0;
            bool ordered           = true;
            for (std::uint32_t i = 0; i < count; ++i)
                capy::run_async(ex)(
                    [](local_datagram_socket& s, char const* d,
                       std::uint32_t& ok) -> capy::task<> {
                        auto [ec, n] =
                            co_await s.send(capy::const_buffer(d, size));
                        if (!ec && n == size)
                            ++ok;
                    }(a, payload[i].data(), sent));
            capy::run_async(ex)(
                [](local_datagram_socket& s, std::uint32_t& got,
                   bool& in_order) -> capy::task<> {
                    std::array<char, size> buf;
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        auto [ec, n] = co_await s.recv(
                            capy::mutable_buffer(buf.data(), size));
                        if (ec || n != size)
                            co_return;
                        std::uint32_t id = 0;
                        std::memcpy(&id, buf.data(), sizeof(id));
                        if (id != i)
                            in_order = false;
                        ++got;
                    }
                }(b, received, ordered));
            ioc.run_for(safety);

            BOOST_TEST_EQ(sent, count);
            BOOST_TEST_EQ(received, count);
            BOOST_TEST(ordered);

            ioc.restart();
        }
    }
#endif

    // Lookups started together on one resolver each complete with
    // their own results.
    void testResolvesKeepTheirResults()
    {
        constexpr int count = 8;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<std::vector<endpoint>, count> found;
            std::array<std::error_code, count> ecs;
            std::array<int, count> resumed{};
            for (int i = 0; i < count; ++i)
                capy::run_async(ex)(
                    [](resolver& r_, int port, std::vector<endpoint>& out,
                       std::error_code& ec_, int& done) -> capy::task<> {
                        auto [ec, eps] = co_await r_.resolve(
                            "127.0.0.1", std::to_string(port),
                            resolve_flags::numeric_host |
                                resolve_flags::numeric_service);
                        ec_ = ec;
                        out = std::move(eps);
                        ++done;
                    }(r, 1000 + i, found[i], ecs[i], resumed[i]));
            ioc.run_for(safety);

            for (int i = 0; i < count; ++i)
            {
                BOOST_TEST_EQ(resumed[i], 1);
                BOOST_TEST(!ecs[i]);
                BOOST_TEST(!found[i].empty());
                for (auto const& ep : found[i])
                    BOOST_TEST_EQ(ep.port(), 1000 + i);
            }

            ioc.restart();
        }
    }

    // Reverse lookups started together each name their own endpoint,
    // alongside a forward lookup.
    void testReverseResolvesKeepTheirNames()
    {
        constexpr int count = 4;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<endpoint_name, count> names;
            std::array<std::error_code, count> ecs;
            std::array<int, count> resumed{};
            std::vector<endpoint> forward;
            std::error_code forward_ec;
            for (int i = 0; i < count; ++i)
                capy::run_async(ex)(
                    [](resolver& r_, int port, endpoint_name& out,
                       std::error_code& ec_, int& done) -> capy::task<> {
                        auto [ec, n] = co_await r_.resolve(
                            endpoint(
                                ipv4_address::loopback(),
                                static_cast<std::uint16_t>(port)),
                            reverse_flags::numeric_host |
                                reverse_flags::numeric_service);
                        ec_ = ec;
                        out = std::move(n);
                        ++done;
                    }(r, 2000 + i, names[i], ecs[i], resumed[i]));
            capy::run_async(ex)(
                [](resolver& r_, std::vector<endpoint>& out,
                   std::error_code& ec_) -> capy::task<> {
                    auto [ec, eps] = co_await r_.resolve(
                        "127.0.0.1", "3000",
                        resolve_flags::numeric_host |
                            resolve_flags::numeric_service);
                    ec_ = ec;
                    out = std::move(eps);
                }(r, forward, forward_ec));
            ioc.run_for(safety);

            for (int i = 0; i < count; ++i)
            {
                BOOST_TEST_EQ(resumed[i], 1);
                BOOST_TEST(!ecs[i]);
                BOOST_TEST_EQ(names[i].service_name, std::to_string(2000 + i));
            }
            BOOST_TEST(!forward_ec);
            BOOST_TEST(!forward.empty());

            ioc.restart();
        }
    }

    // cancel() reaches every pending lookup, and the resolver keeps
    // working afterwards.
    void testCancelReachesAllResolves()
    {
        constexpr int count = 4;
        std::array<int, count> resumed{};
        std::array<std::error_code, count> ecs;
        std::vector<endpoint> after;
        std::error_code after_ec;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        for (int i = 0; i < count; ++i)
            capy::run_async(ex)(
                [](resolver& r_, std::error_code& ec_,
                   int& done) -> capy::task<> {
                    auto [ec, eps] = co_await r_.resolve(
                        "127.0.0.1", "80",
                        resolve_flags::numeric_host |
                            resolve_flags::numeric_service);
                    ec_ = ec;
                    ++done;
                }(r, ecs[i], resumed[i]));
        capy::run_async(ex)([](resolver& r_) -> capy::task<> {
            r_.cancel();
            co_return;
        }(r));
        ioc.run_for(safety);
        ioc.restart();
        capy::run_async(ex)(
            [](resolver& r_, std::vector<endpoint>& out,
               std::error_code& ec_) -> capy::task<> {
                auto [ec, eps] = co_await r_.resolve(
                    "127.0.0.1", "80",
                    resolve_flags::numeric_host |
                        resolve_flags::numeric_service);
                ec_ = ec;
                out = std::move(eps);
            }(r, after, after_ec));
        ioc.run_for(safety);

        // A lookup the cancel reached in time ends canceled; one that
        // finished first keeps its result.
        for (int i = 0; i < count; ++i)
        {
            BOOST_TEST_EQ(resumed[i], 1);
            BOOST_TEST(!ecs[i] || ecs[i] == capy::cond::canceled);
        }
        BOOST_TEST(!after_ec);
        BOOST_TEST(!after.empty());
    }

    struct listener
    {
        tcp_acceptor acc;
        endpoint ep;

        explicit listener(io_context& ioc) : acc(ioc)
        {
            BOOST_TEST(!acc.open());
            BOOST_TEST(!acc.set_option(socket_option::reuse_address(true)));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            ep =
                endpoint(ipv4_address::loopback(), acc.local_endpoint().port());
        }
    };

    static capy::task<>
    connect_all(std::vector<tcp_socket>& clients, endpoint ep, int& connected)
    {
        for (auto& c : clients)
        {
            auto [ec] = co_await c.connect(ep);
            if (!ec)
                ++connected;
        }
    }

    // Accepts started together each take their own connection, through
    // either overload.
    void testAcceptsEachTakeOne()
    {
        constexpr int count = 8;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        listener l(ioc);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<int, count> resumed{};
            std::array<std::error_code, count> ecs;
            std::array<std::uint16_t, count> peer_ports{};
            int connected = 0;
            std::vector<tcp_socket> peers;
            std::vector<tcp_socket> clients;
            for (int i = 0; i < count; ++i)
            {
                peers.emplace_back(ioc);
                clients.emplace_back(ioc);
            }

            for (int i = 0; i < count; ++i)
            {
                if (i % 2 == 0)
                    capy::run_async(ex)(
                        [](tcp_acceptor& a, tcp_socket& p, std::error_code& ec_,
                           std::uint16_t& port, int& done) -> capy::task<> {
                            auto [ec] = co_await a.accept(p);
                            ec_       = ec;
                            if (!ec)
                                port = p.remote_endpoint().port();
                            ++done;
                        }(l.acc, peers[i], ecs[i], peer_ports[i], resumed[i]));
                else
                    capy::run_async(ex)(
                        [](tcp_acceptor& a, tcp_socket& p, std::error_code& ec_,
                           std::uint16_t& port, int& done) -> capy::task<> {
                            auto [ec, s] = co_await a.accept();
                            ec_          = ec;
                            if (!ec)
                            {
                                port = s.remote_endpoint().port();
                                p    = std::move(s);
                            }
                            ++done;
                        }(l.acc, peers[i], ecs[i], peer_ports[i], resumed[i]));
            }
            capy::run_async(ex)(connect_all(clients, l.ep, connected));
            ioc.run_for(safety);

            BOOST_TEST_EQ(connected, count);
            std::vector<std::uint16_t> client_ports;
            for (auto& c : clients)
                client_ports.push_back(c.local_endpoint().port());
            for (int i = 0; i < count; ++i)
            {
                BOOST_TEST_EQ(resumed[i], 1);
                BOOST_TEST(!ecs[i]);
                BOOST_TEST(peers[i].is_open());
                int matches = 0;
                for (auto port : client_ports)
                    if (port == peer_ports[i])
                        ++matches;
                BOOST_TEST_EQ(matches, 1);
            }
            for (int i = 0; i < count; ++i)
                for (int j = i + 1; j < count; ++j)
                    BOOST_TEST(peer_ports[i] != peer_ports[j]);

            ioc.restart();
        }
    }

    // A stop on one of several pending accepts completes it alone; the
    // others still take connections.
    void testStopOneAccept()
    {
        std::array<int, 3> resumed{};
        std::array<std::error_code, 3> ecs;
        int connected = 0;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        listener l(ioc);

        std::vector<tcp_socket> peers;
        std::vector<tcp_socket> clients;
        for (int i = 0; i < 3; ++i)
            peers.emplace_back(ioc);
        for (int i = 0; i < 2; ++i)
            clients.emplace_back(ioc);

        auto accepter = [](tcp_acceptor& a, tcp_socket& p, std::error_code& ec_,
                           int& done) -> capy::task<> {
            auto [ec] = co_await a.accept(p);
            ec_       = ec;
            ++done;
        };
        std::stop_source stop_b;
        capy::run_async(ex)(accepter(l.acc, peers[0], ecs[0], resumed[0]));
        capy::run_async(ex, stop_b.get_token())(
            accepter(l.acc, peers[1], ecs[1], resumed[1]));
        capy::run_async(ex)(accepter(l.acc, peers[2], ecs[2], resumed[2]));
        capy::run_async(ex)(
            [](std::stop_source& s, listener& l_, std::vector<tcp_socket>& cs,
               int& n) -> capy::task<> {
                s.request_stop();
                co_await connect_all(cs, l_.ep, n);
            }(stop_b, l, clients, connected));
        ioc.run_for(safety);

        BOOST_TEST_EQ(resumed[1], 1);
        BOOST_TEST(ecs[1] == capy::cond::canceled);
        BOOST_TEST_EQ(connected, 2);
        BOOST_TEST_EQ(resumed[0], 1);
        BOOST_TEST(!ecs[0]);
        BOOST_TEST(peers[0].is_open());
        BOOST_TEST_EQ(resumed[2], 1);
        BOOST_TEST(!ecs[2]);
        BOOST_TEST(peers[2].is_open());
    }

    // close() completes every pending accept.
    void testCloseCompletesAllAccepts()
    {
        std::array<int, 3> resumed{};
        std::array<std::error_code, 3> ecs;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        listener l(ioc);

        std::vector<tcp_socket> peers;
        for (int i = 0; i < 3; ++i)
            peers.emplace_back(ioc);
        for (int i = 0; i < 3; ++i)
            capy::run_async(ex)(
                [](tcp_acceptor& a, tcp_socket& p, std::error_code& ec_,
                   int& done) -> capy::task<> {
                    auto [ec] = co_await a.accept(p);
                    ec_       = ec;
                    ++done;
                }(l.acc, peers[i], ecs[i], resumed[i]));
        capy::run_async(ex)([](tcp_acceptor& a) -> capy::task<> {
            a.close();
            co_return;
        }(l.acc));
        ioc.run_for(safety);

        for (int i = 0; i < 3; ++i)
        {
            BOOST_TEST_EQ(resumed[i], 1);
            BOOST_TEST(ecs[i] == capy::cond::canceled);
            BOOST_TEST(!peers[i].is_open());
        }
    }

    // Unix domain accepts started together each take their own
    // connection.
    void testLocalAcceptsEachTakeOne()
    {
        constexpr int count = 4;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        test::temp_socket_dir path;
        auto ep = test::must(make_local_endpoint(path.path()));
        local_stream_acceptor acc(ioc, ep);

        // A second round reuses the records the first left cached.
        for (int round = 0; round < 2; ++round)
        {
            std::array<int, count> resumed{};
            std::array<std::error_code, count> ecs;
            int connected = 0;
            std::vector<local_stream_socket> peers;
            std::vector<local_stream_socket> clients;
            for (int i = 0; i < count; ++i)
            {
                peers.emplace_back(ioc);
                clients.emplace_back(ioc);
            }
            for (int i = 0; i < count; ++i)
                capy::run_async(ex)(
                    [](local_stream_acceptor& a, local_stream_socket& p,
                       std::error_code& ec_, int& done) -> capy::task<> {
                        auto [ec] = co_await a.accept(p);
                        ec_       = ec;
                        ++done;
                    }(acc, peers[i], ecs[i], resumed[i]));
            capy::run_async(ex)(
                [](std::vector<local_stream_socket>& cs, local_endpoint to,
                   int& n) -> capy::task<> {
                    for (auto& c : cs)
                    {
                        auto [ec] = co_await c.connect(to);
                        if (!ec)
                            ++n;
                    }
                }(clients, ep, connected));
            ioc.run_for(safety);

            BOOST_TEST_EQ(connected, count);
            for (int i = 0; i < count; ++i)
            {
                BOOST_TEST_EQ(resumed[i], 1);
                BOOST_TEST(!ecs[i]);
                BOOST_TEST(peers[i].is_open());
            }

            ioc.restart();
        }
    }

    // A receive whose finished result waits for its caller reports a
    // stop that lands meanwhile only if nothing was transferred, and
    // then leaves the source untouched.
    void testPostedEmptyReceiveStopKeepsSource()
    {
        io_context_options opts;
        opts.inline_budget_max = 0;
        io_context ioc(Backend, opts);
        auto ex = ioc.get_executor();
        pair p(ioc);

        capy::run_async(ex)([](pair& p_) -> capy::task<> {
            std::ignore = co_await p_.tx.send_to(
                capy::const_buffer(nullptr, 0), p_.to_rx);
            // Loopback delivery can lag the send (macOS); the receive
            // below must find the datagram already queued.
            std::ignore = co_await p_.rx.wait(wait_type::read);
        }(p));
        ioc.run_for(safety);
        ioc.restart();

        endpoint const sentinel(ipv4_address::loopback(), 9);
        endpoint source = sentinel;
        std::error_code ec;
        std::size_t n = 1;
        std::stop_source stop;
        capy::run_async(ex, stop.get_token())(
            [](udp_socket& s, endpoint& src, std::error_code& out_ec,
               std::size_t& out_n) -> capy::task<> {
                char b = 0;
                auto [e, k] =
                    co_await s.recv_from(capy::mutable_buffer(&b, 1), src);
                out_ec = e;
                out_n  = k;
            }(p.rx, source, ec, n));
        capy::run_async(ex)([](std::stop_source& s) -> capy::task<> {
            s.request_stop();
            co_return;
        }(stop));
        ioc.run_for(safety);

        BOOST_TEST(ec == capy::cond::canceled);
        BOOST_TEST_EQ(n, 0u);
        BOOST_TEST(source == sentinel);

        // The stopped receive took the empty datagram rather than
        // parking: the next one received is the next one sent.
        ioc.restart();
        result after;
        capy::run_async(ex)(concurrent_message_ops_detail::receive(p.rx, after));
        capy::run_async(ex)(send_bytes(p, "x", 1));
        ioc.run_for(safety);
        BOOST_TEST_EQ(after.resumed, 1);
        BOOST_TEST_EQ(after.n, 1u);
        BOOST_TEST_EQ(after.byte, 'x');
    }

    // An object whose caches grew is cancelled, closed and recycled for
    // the next one made, which starts with every record free. With no
    // inline budget every result goes through a record, so sends grow
    // their caches too.
    void testRecycleAfterConcurrency()
    {
        io_context_options opts;
        opts.inline_budget_max = 0;
        io_context ioc(Backend, opts);
        auto ex = ioc.get_executor();

        for (int round = 0; round < 2; ++round)
        {
            resolver r(ioc);
            std::array<int, 4> done{};
            for (int i = 0; i < 2; ++i)
            {
                capy::run_async(ex)([](resolver& r_, int& d) -> capy::task<> {
                    std::ignore = co_await r_.resolve(
                        "127.0.0.1", "80",
                        resolve_flags::numeric_host |
                            resolve_flags::numeric_service);
                    ++d;
                }(r, done[i]));
                capy::run_async(ex)([](resolver& r_, int& d) -> capy::task<> {
                    std::ignore = co_await r_.resolve(
                        endpoint(ipv4_address::loopback(), 80),
                        reverse_flags::numeric_host |
                            reverse_flags::numeric_service);
                    ++d;
                }(r, done[2 + i]));
            }
            ioc.run_for(safety);
            ioc.restart();
            r.cancel();
            for (int d : done)
                BOOST_TEST_EQ(d, 1);
        }

        for (int round = 0; round < 2; ++round)
        {
            pair p(ioc);
            std::array<result, 3> rs;
            for (auto& x : rs)
                capy::run_async(ex)(
                    concurrent_message_ops_detail::receive(p.rx, x));
            for (char const* b : {"a", "b", "c"})
                capy::run_async(ex)(send_bytes(p, b, 1));
            ioc.run_for(safety);
            ioc.restart();
            for (auto& x : rs)
                BOOST_TEST(!x.ec);
            p.rx.cancel();
            p.tx.cancel();
        }

#if BOOST_COROSIO_POSIX
        for (int round = 0; round < 2; ++round)
        {
            local_datagram_socket a(ioc), b(ioc);
            BOOST_TEST(!connect_pair(a, b));
            std::array<result, 3> rs;
            for (auto& x : rs)
                capy::run_async(ex)(local_receive(b, x));
            for (char const* d : {"a", "b", "c"})
                capy::run_async(ex)(local_send_bytes(a, d, 1));
            ioc.run_for(safety);
            ioc.restart();
            for (auto& x : rs)
                BOOST_TEST(!x.ec);
            a.cancel();
            b.cancel();
        }
#endif

        for (int round = 0; round < 2; ++round)
        {
            test::temp_socket_dir dir;
            auto ep = test::must(make_local_endpoint(dir.path()));
            local_stream_acceptor acc(ioc, ep);
            std::vector<local_stream_socket> peers, clients;
            for (int i = 0; i < 3; ++i)
            {
                peers.emplace_back(ioc);
                clients.emplace_back(ioc);
            }
            int connected = 0;
            for (auto& p : peers)
                capy::run_async(ex)(
                    [](local_stream_acceptor& a,
                       local_stream_socket& s) -> capy::task<> {
                        std::ignore = co_await a.accept(s);
                    }(acc, p));
            capy::run_async(ex)(
                [](std::vector<local_stream_socket>& cs, local_endpoint to,
                   int& n) -> capy::task<> {
                    for (auto& c : cs)
                    {
                        auto [ec] = co_await c.connect(to);
                        if (!ec)
                            ++n;
                    }
                }(clients, ep, connected));
            ioc.run_for(safety);
            ioc.restart();
            BOOST_TEST_EQ(connected, 3);
            acc.cancel();
        }

        for (int round = 0; round < 2; ++round)
        {
            listener l(ioc);
            std::vector<tcp_socket> peers, clients;
            for (int i = 0; i < 3; ++i)
            {
                peers.emplace_back(ioc);
                clients.emplace_back(ioc);
            }
            int connected = 0;
            for (auto& p : peers)
                capy::run_async(ex)(
                    [](tcp_acceptor& a, tcp_socket& s) -> capy::task<> {
                        std::ignore = co_await a.accept(s);
                    }(l.acc, p));
            capy::run_async(ex)(connect_all(clients, l.ep, connected));
            ioc.run_for(safety);
            ioc.restart();
            BOOST_TEST_EQ(connected, 3);
            l.acc.cancel();
        }
    }

    void run()
    {
        testReceivesInOrder();
        testSendsFromManyCallers();
        testStopOneOfThree();
        testCancelCompletesAll();
        testCloseCompletesAll();
        testDatagramsAcrossThreads();
#if BOOST_COROSIO_POSIX
        testLocalReceives();
        testLocalCancelAndCloseReceives();
        testLocalPostedResults();
#endif
#if defined(__linux__)
        // BSD and macOS fail a send into a full peer buffer with ENOBUFS
        // instead of parking it.
        testParkedSendsKeepOrder();
        testLocalParkedSendsStopAndClose();
#endif
        testResolvesKeepTheirResults();
        testReverseResolvesKeepTheirNames();
        testCancelReachesAllResolves();
        testAcceptsEachTakeOne();
        testStopOneAccept();
        testCloseCompletesAllAccepts();
        testLocalAcceptsEachTakeOne();
        testRecycleAfterConcurrency();
        testPostedEmptyReceiveStopKeepsSource();
    }
};

COROSIO_BACKEND_TESTS(
    concurrent_message_ops_test, "boost.corosio.concurrent_message_ops")

} // namespace boost::corosio
