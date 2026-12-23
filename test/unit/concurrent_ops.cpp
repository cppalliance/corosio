//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// An object allows one awaited operation of each kind in flight. A
// second of the same kind, started before the first caller resumed,
// completes at once with operation_in_progress and leaves the first
// undisturbed, identically on every backend.

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <csignal>
#include <cstddef>
#include <stop_token>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "wait_helpers.hpp"

namespace boost::corosio {

namespace concurrent_ops_detail {

struct caller
{
    int resumed   = 0;
    int destroyed = 0;
    // A second caller starting after the first resumed is not concurrent.
    bool first_resumed_at_start = false;
    std::error_code ec;
    std::size_t n = 0;
};

// Counts a frame destroyed while suspended in its co_await.
struct frame_probe
{
    caller& c;
    bool done = false;

    ~frame_probe()
    {
        if (!done)
            ++c.destroyed;
    }
};

// Await `make()` and record how the caller came back.
template<class MakeAwaitable>
capy::task<>
track(caller& c, caller const* first, MakeAwaitable make)
{
    c.first_resumed_at_start = first && first->resumed != 0;
    frame_probe p{c};
    auto r = co_await make();
    p.done = true;
    ++c.resumed;
    c.ec    = std::get<0>(r);
    using R = decltype(r);
    if constexpr (std::tuple_size_v<R> > 1)
        if constexpr (std::is_same_v<std::tuple_element_t<1, R>, std::size_t>)
            c.n = std::get<1>(r);
}

inline void
check_first(caller const& c)
{
    BOOST_TEST_EQ(c.resumed, 1);
    BOOST_TEST_EQ(c.destroyed, 0);
    BOOST_TEST(!c.ec);
}

inline void
check_second(caller const& c)
{
    BOOST_TEST_EQ(c.resumed, 1);
    BOOST_TEST_EQ(c.destroyed, 0);
    if (c.first_resumed_at_start)
        BOOST_TEST(!c.ec);
    else
        BOOST_TEST(c.ec == std::errc::operation_in_progress);
}

} // namespace concurrent_ops_detail

template<auto Backend>
struct concurrent_ops_test
{
    using caller = concurrent_ops_detail::caller;

    static constexpr auto safety = std::chrono::seconds(5);

    template<class MakeAwaitable>
    static capy::task<>
    track(caller& c, caller const* first, MakeAwaitable make)
    {
        return concurrent_ops_detail::track(c, first, std::move(make));
    }

    void testTwoReads()
    {
        // Outlive the io_context, whose teardown may destroy a lost frame.
        caller a, b, again;
        char buf_a[1]     = {};
        char buf_b[1]     = {};
        char buf_again[1] = {};

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        auto read_into = [&s1](char* buf) {
            return [&s1, buf] {
                return s1.read_some(capy::mutable_buffer(buf, 1));
            };
        };
        auto peer = [&]() -> capy::task<> {
            (void)co_await s2.write_some(capy::const_buffer("1", 1));
            (void)co_await s2.write_some(capy::const_buffer("2", 1));
        };

        capy::run_async(ex)(track(a, nullptr, read_into(buf_a)));
        capy::run_async(ex)(track(b, &a, read_into(buf_b)));
        capy::run_async(ex)(peer());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        BOOST_TEST_EQ(a.n, 1u);
        BOOST_TEST_EQ(buf_a[0], '1');
        concurrent_ops_detail::check_second(b);

        // The refusal left the kind free once the first caller resumed.
        ioc.restart();
        capy::run_async(ex)(track(again, nullptr, read_into(buf_again)));
        ioc.run_for(safety);
        concurrent_ops_detail::check_first(again);
        BOOST_TEST_EQ(buf_again[0], '2');
    }

    void testTwoWrites()
    {
        caller a, b;
        std::string received;

        // On IOCP the first write's packet must still be queued for the
        // second to overlap it, so the mode is off.
        io_context ioc(Backend, test::through_port(), 1);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        auto write = [&s1](char const* byte) {
            return [&s1, byte] {
                return s1.write_some(capy::const_buffer(byte, 1));
            };
        };

        capy::run_async(ex)(track(a, nullptr, write("a")));
        capy::run_async(ex)(track(b, &a, write("b")));
        ioc.run_for(safety);

        // Every byte reported written must reach the peer, in order.
        auto drain = [&]() -> capy::task<> {
            char buf[16];
            for (;;)
            {
                auto [ec, n] = co_await s2.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                received.append(buf, n);
                if (ec)
                    break;
            }
        };

        std::ignore = s1.shutdown(tcp_socket::shutdown_send);
        capy::run_async(ex)(drain());
        ioc.restart();
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        BOOST_TEST_EQ(a.n, 1u);
        concurrent_ops_detail::check_second(b);
        BOOST_TEST_EQ(received, b.ec ? "a" : "ab");
    }

    // One read and one write is the combination the contract allows.
    void testReadAndWriteTogether()
    {
        caller r, w;
        char buf[1] = {};

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        capy::run_async(ex)(track(r, nullptr, [&] {
            return s1.read_some(capy::mutable_buffer(buf, 1));
        }));
        capy::run_async(ex)(track(w, nullptr, [&] {
            return s1.write_some(capy::const_buffer("w", 1));
        }));
        auto peer = [&]() -> capy::task<> {
            char c[1];
            (void)co_await s2.read_some(capy::mutable_buffer(c, 1));
            (void)co_await s2.write_some(capy::const_buffer("r", 1));
        };
        capy::run_async(ex)(peer());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(r);
        BOOST_TEST_EQ(buf[0], 'r');
        concurrent_ops_detail::check_first(w);
    }

    // A write parked on a full send buffer is still in flight when the
    // second starts, so the second is refused whatever the backend.
    void testTwoParkedWrites()
    {
        caller a, b;

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::make_backpressured_pair(ioc);
        if (test::fill_send_buffer(s1.native_handle()) == 0)
            return;

        auto write = [&s1](char const* byte) {
            return [&s1, byte] {
                return s1.write_some(capy::const_buffer(byte, 1));
            };
        };
        capy::run_async(ex)(track(a, nullptr, write("a")));
        test::park(ioc);
        // IOCP takes an overlapped send even when the buffer is full.
        if (a.resumed != 0)
            return;

        capy::run_async(ex)(track(b, &a, write("b")));
        test::park(ioc);
        BOOST_TEST_EQ(b.resumed, 1);
        BOOST_TEST(!b.first_resumed_at_start);
        BOOST_TEST(b.ec == std::errc::operation_in_progress);

        // Darwin may make room on its own, completing the first write.
        s1.cancel();
        ioc.restart();
        ioc.run_for(safety);
        BOOST_TEST_EQ(a.resumed, 1);
        BOOST_TEST(!a.ec || a.ec == capy::cond::canceled);
    }

    // Waits of different directions pend together; a second wait of
    // one direction is refused.
    void testWaitsByDirection()
    {
        caller rd, wr, again;

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        capy::run_async(ex)(
            track(rd, nullptr, [&] { return s1.wait(wait_type::read); }));
        capy::run_async(ex)(
            track(wr, nullptr, [&] { return s1.wait(wait_type::write); }));
        capy::run_async(ex)(
            track(again, &rd, [&] { return s1.wait(wait_type::read); }));
        auto make_readable = [&]() -> capy::task<> {
            (void)co_await s2.write_some(capy::const_buffer("x", 1));
        };
        capy::run_async(ex)(make_readable());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(rd);
        concurrent_ops_detail::check_first(wr);
        concurrent_ops_detail::check_second(again);
    }

    // A wait kind outside the three is an error wait, so it is refused
    // beside a pending error wait and pends beside a read wait.
    void testUnnamedWaitKindIsErrorWait()
    {
        caller er, unnamed, rd;

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        std::stop_source ss;
        capy::run_async(ex, ss.get_token())(
            track(er, nullptr, [&] { return s1.wait(wait_type::error); }));
        capy::run_async(ex)(track(
            unnamed, &er, [&] { return s1.wait(static_cast<wait_type>(7)); }));
        capy::run_async(ex)(
            track(rd, nullptr, [&] { return s1.wait(wait_type::read); }));
        auto finish = [&]() -> capy::task<> {
            (void)co_await s2.write_some(capy::const_buffer("x", 1));
            ss.request_stop();
        };
        capy::run_async(ex)(finish());
        ioc.run_for(safety);

        BOOST_TEST_EQ(er.resumed, 1);
        BOOST_TEST(er.ec == capy::cond::canceled);
        concurrent_ops_detail::check_second(unnamed);
        concurrent_ops_detail::check_first(rd);
    }

    // The native awaitables claim the same kinds, so a second native
    // read, or a read through the base class, is refused as well.
    void testNativeReads()
    {
        caller a, b, c;
        char buf_a[1] = {};
        char buf_b[1] = {};
        char buf_c[1] = {};

        native_io_context<Backend> ctx;
        auto ex = ctx.get_executor();
        native_tcp_acceptor<Backend> acc(ctx);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto const port = acc.local_endpoint().port();

        tcp_socket peer(ctx);
        native_tcp_socket<Backend> s(ctx);
        BOOST_TEST(!s.open());
        std::error_code aec, cec;
        auto accepter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.accept(peer);
            aec       = ec;
        };
        auto connecter = [&]() -> capy::task<> {
            auto [ec] =
                co_await s.connect(endpoint(ipv4_address::loopback(), port));
            cec = ec;
        };
        capy::run_async(ex)(accepter());
        capy::run_async(ex)(connecter());
        ctx.run_for(safety);
        BOOST_TEST(!aec);
        BOOST_TEST(!cec);
        ctx.restart();

        tcp_socket& base = s;
        capy::run_async(ex)(track(a, nullptr, [&] {
            return s.read_some(capy::mutable_buffer(buf_a, 1));
        }));
        capy::run_async(ex)(track(b, &a, [&] {
            return s.read_some(capy::mutable_buffer(buf_b, 1));
        }));
        capy::run_async(ex)(track(c, &a, [&] {
            return base.read_some(capy::mutable_buffer(buf_c, 1));
        }));
        auto writer = [&]() -> capy::task<> {
            (void)co_await peer.write_some(capy::const_buffer("1", 1));
        };
        capy::run_async(ex)(writer());
        ctx.run_for(safety);

        concurrent_ops_detail::check_first(a);
        BOOST_TEST_EQ(buf_a[0], '1');
        concurrent_ops_detail::check_second(b);
        concurrent_ops_detail::check_second(c);
    }

    // A cancelled operation frees its kind for the next one.
    void testCancelReleases()
    {
        caller a, again;
        char buf[1] = {};

        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        std::stop_source ss;
        capy::run_async(ex, ss.get_token())(track(a, nullptr, [&] {
            return s1.read_some(capy::mutable_buffer(buf, 1));
        }));
        auto stop = [&]() -> capy::task<> {
            ss.request_stop();
            co_return;
        };
        capy::run_async(ex)(stop());
        ioc.run_for(safety);
        BOOST_TEST_EQ(a.resumed, 1);
        BOOST_TEST(a.ec == capy::cond::canceled);

        ioc.restart();
        capy::run_async(ex)(track(again, nullptr, [&] {
            return s1.read_some(capy::mutable_buffer(buf, 1));
        }));
        auto send_byte = [&]() -> capy::task<> {
            (void)co_await s2.write_some(capy::const_buffer("y", 1));
        };
        capy::run_async(ex)(send_byte());
        ioc.run_for(safety);
        concurrent_ops_detail::check_first(again);
        BOOST_TEST_EQ(buf[0], 'y');
    }

    // Both accept overloads share one kind.
    void testTwoAccepts()
    {
        caller a, b;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());

        tcp_socket peer(ioc), client(ioc);
        BOOST_TEST(!client.open());

        capy::run_async(ex)(
            track(a, nullptr, [&] { return acc.accept(peer); }));
        capy::run_async(ex)(track(b, &a, [&] { return acc.accept(); }));
        auto connect = [&]() -> capy::task<> {
            auto [ec] = co_await client.connect(ep);
            BOOST_TEST(!ec);
        };
        capy::run_async(ex)(connect());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        BOOST_TEST(peer.is_open());
        concurrent_ops_detail::check_second(b);
    }

    void testTwoAcceptorWaits()
    {
        caller a, b;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());

        tcp_socket client(ioc);
        BOOST_TEST(!client.open());

        capy::run_async(ex)(
            track(a, nullptr, [&] { return acc.wait(wait_type::read); }));
        capy::run_async(ex)(
            track(b, &a, [&] { return acc.wait(wait_type::read); }));
        auto connect = [&]() -> capy::task<> {
            auto [ec] = co_await client.connect(ep);
            BOOST_TEST(!ec);
        };
        capy::run_async(ex)(connect());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        concurrent_ops_detail::check_second(b);
    }

    // recv and recv_from share one kind: some backends keep a single
    // record for them.
    void testUdpReceivesShareOneKind()
    {
        caller a, b;
        char buf_a[1] = {};
        char buf_b[1] = {};
        endpoint source;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket rx(ioc), tx(ioc);
        BOOST_TEST(!rx.open());
        BOOST_TEST(!rx.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!tx.open());
        auto ep =
            endpoint(ipv4_address::loopback(), rx.local_endpoint().port());

        // The awaitables refer to their buffers, so these outlive them.
        capy::mutable_buffer mb_a(buf_a, 1);
        capy::mutable_buffer mb_b(buf_b, 1);
        capy::run_async(ex)(
            track(a, nullptr, [&] { return rx.recv_from(mb_a, source); }));
        capy::run_async(ex)(track(b, &a, [&] { return rx.recv(mb_b); }));
        auto send_datagram = [&]() -> capy::task<> {
            (void)co_await tx.send_to(capy::const_buffer("d", 1), ep);
        };
        capy::run_async(ex)(send_datagram());
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        BOOST_TEST_EQ(buf_a[0], 'd');
        concurrent_ops_detail::check_second(b);
    }

    void testTwoResolves()
    {
        caller a, b;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        auto resolve = [&r] {
            return r.resolve(
                "127.0.0.1", "80",
                resolve_flags::numeric_host | resolve_flags::numeric_service);
        };
        capy::run_async(ex)(track(a, nullptr, resolve));
        capy::run_async(ex)(track(b, &a, resolve));
        ioc.run_for(safety);

        concurrent_ops_detail::check_first(a);
        concurrent_ops_detail::check_second(b);
    }

    void testTwoSignalWaits()
    {
        caller a, b;

        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        signal_set s(ioc, SIGTERM);

        std::stop_source ss;
        capy::run_async(
            ex, ss.get_token())(track(a, nullptr, [&] { return s.wait(); }));
        capy::run_async(ex)(track(b, &a, [&] { return s.wait(); }));
        auto stop = [&]() -> capy::task<> {
            ss.request_stop();
            co_return;
        };
        capy::run_async(ex)(stop());
        ioc.run_for(safety);

        BOOST_TEST_EQ(a.resumed, 1);
        BOOST_TEST(a.ec == capy::cond::canceled);
        concurrent_ops_detail::check_second(b);
    }

    void run()
    {
        testTwoReads();
        testTwoWrites();
        testTwoParkedWrites();
        testReadAndWriteTogether();
        testWaitsByDirection();
        testUnnamedWaitKindIsErrorWait();
        testNativeReads();
        testCancelReleases();
        testTwoAccepts();
        testTwoAcceptorWaits();
        testUdpReceivesShareOneKind();
        testTwoResolves();
        testTwoSignalWaits();
    }
};

COROSIO_BACKEND_TESTS(concurrent_ops_test, "boost.corosio.concurrent_ops")

} // namespace boost::corosio
