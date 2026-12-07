//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/native/native_socket_option.hpp>
#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <system_error>
#include <type_traits>
#include <utility>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct native_tcp_socket_test
{
    // Shadow-engagement checks: the native overload must return a
    // distinct awaitable type from the base. If a shadow is broken
    // (e.g. signature drift, missing override), these fail at compile
    // time. The check is unevaluated; no runtime cost.
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_tcp_socket<Backend>&>().read_some(
                std::declval<capy::mutable_buffer>())),
            decltype(std::declval<io_stream&>().read_some(
                std::declval<capy::mutable_buffer>()))>,
        "native_tcp_socket::read_some must shadow io_stream::read_some");
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_tcp_socket<Backend>&>().write_some(
                std::declval<capy::const_buffer>())),
            decltype(std::declval<io_stream&>().write_some(
                std::declval<capy::const_buffer>()))>,
        "native_tcp_socket::write_some must shadow io_stream::write_some");
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_tcp_socket<Backend>&>().connect(
                std::declval<endpoint>())),
            decltype(std::declval<tcp_socket&>().connect(
                std::declval<endpoint>()))>,
        "native_tcp_socket::connect must shadow tcp_socket::connect");
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_tcp_socket<Backend>&>().wait(
                wait_type::read)),
            decltype(std::declval<tcp_socket&>().wait(wait_type::read))>,
        "native_tcp_socket::wait must shadow tcp_socket::wait");

    void testSocketConstruct()
    {
        native_io_context<Backend> ctx;
        native_tcp_socket<Backend> s(ctx);
        BOOST_TEST_PASS();
    }

    void testSocketMoveConstruct()
    {
        native_io_context<Backend> ctx;
        native_tcp_socket<Backend> s1(ctx);
        BOOST_TEST(!s1.open());
        BOOST_TEST(s1.is_open());

        native_tcp_socket<Backend> s2(std::move(s1));
        BOOST_TEST(s2.is_open());
    }

    void testSocketPolymorphicSlice()
    {
        native_io_context<Backend> ctx;
        native_tcp_socket<Backend> ns(ctx);
        BOOST_TEST(!ns.open());

        tcp_socket& base = ns;
        BOOST_TEST(base.is_open());

        [[maybe_unused]] io_stream& stream_base = ns;

        [[maybe_unused]] io_read_stream& read_base = ns;

        [[maybe_unused]] io_write_stream& write_base = ns;

        BOOST_TEST_PASS();
    }

    // Exercise the shadowed wait() awaitable. A connected socket with
    // an empty send buffer probes writable, so wait_type::write
    // resolves without parking on every backend.
    void testWait()
    {
        native_io_context<Backend> ioc;
        auto [s1, s2] = test::must(
            test::make_socket_pair<
                native_tcp_socket<Backend>, native_tcp_acceptor<Backend>>(ioc));

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::write);
            wait_ec   = ec;
            wait_done = true;
        };
        capy::run_async(ioc.get_executor())(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);
    }

    // Exercise inline native_socket_option types on a TCP socket so the
    // boolean<IPPROTO_TCP, TCP_NODELAY> instantiation is fully hit.
    void testNativeNoDelay()
    {
        native_io_context<Backend> ctx;
        native_tcp_socket<Backend> s(ctx);
        BOOST_TEST(!s.open());

        test::must_ok(s.set_option(native_socket_option::no_delay(true)));
        auto nd =
            test::must(s.template get_option<native_socket_option::no_delay>());
        BOOST_TEST(nd.value());

        test::must_ok(s.set_option(native_socket_option::no_delay(false)));
        nd =
            test::must(s.template get_option<native_socket_option::no_delay>());
        BOOST_TEST(!nd.value());

        // Cover member accessors on the inline boolean<>.
        native_socket_option::no_delay direct(true);
        BOOST_TEST(direct.value());
        BOOST_TEST_EQ(direct.size(family::v4), sizeof(int));
        BOOST_TEST(direct.data(family::v4) != nullptr);
        BOOST_TEST_EQ(direct.level(family::v4), IPPROTO_TCP);
        BOOST_TEST_EQ(direct.name(family::v4), TCP_NODELAY);

        native_socket_option::no_delay const& cd = direct;
        BOOST_TEST(cd.data(family::v4) != nullptr);

        s.close();
    }

    void testConnectAutoOpens()
    {
        // connect() auto-opens like the base class: the failure (no
        // listener on the target port) comes from the connect attempt,
        // not from a closed descriptor, and the socket ends up open.
        native_io_context<Backend> ioc;
        native_tcp_socket<Backend> s(ioc);
        BOOST_TEST_EQ(s.is_open(), false);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto [ec] =
                co_await s.connect(endpoint(ipv4_address::loopback(), 1));
            BOOST_TEST(ec != std::errc::bad_file_descriptor);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
        BOOST_TEST(s.is_open());
    }

    // Stream operations on a closed socket complete with
    // bad_file_descriptor instead of dispatching.
    void testClosedOpsComplete()
    {
        native_io_context<Backend> ioc;
        native_tcp_socket<Backend> s(ioc);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char buf[8] = {};

            auto [rec, rn] =
                co_await s.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            BOOST_TEST(rec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(rn, 0u);

            auto [wec, wn] =
                co_await s.write_some(capy::const_buffer(buf, sizeof(buf)));
            BOOST_TEST(wec == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(wn, 0u);

            auto [rec0, rn0] =
                co_await s.read_some(capy::mutable_buffer(buf, 0));
            BOOST_TEST(rec0 == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(rn0, 0u);

            auto [wec0, wn0] =
                co_await s.write_some(capy::const_buffer(buf, 0));
            BOOST_TEST(wec0 == std::errc::bad_file_descriptor);
            BOOST_TEST_EQ(wn0, 0u);

            auto [tec] = co_await s.wait(wait_type::read);
            BOOST_TEST(tec == std::errc::bad_file_descriptor);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void run()
    {
        testConnectAutoOpens();
        testClosedOpsComplete();
        testSocketConstruct();
        testSocketMoveConstruct();
        testSocketPolymorphicSlice();
        testWait();
        testNativeNoDelay();
    }
};

COROSIO_BACKEND_TESTS(native_tcp_socket_test, "boost.corosio.native.tcp_socket")

} // namespace boost::corosio
