//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/test/mocket.hpp>

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/native/native_tcp_acceptor.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/buffers/make_buffer.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/test/fuse.hpp>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio::test {

// Mocket-specific tests

struct mocket_test
{
    void testProvideExpect()
    {
        io_context ioc;
        capy::test::fuse f;

        // Create mocket paired with a socket
        auto [m, peer] = must(make_mocket_pair(ioc, f));
        BOOST_TEST(m.is_open());
        BOOST_TEST(peer.is_open());

        // Stage data for mocket's reads (from provide buffer)
        m.provide("staged_read_data");

        // Set expectation for mocket's writes
        m.expect("expected_write");

        auto task = [](mocket& m_ref) -> capy::task<> {
            char buf[32] = {};

            // Mocket reads from its own provide buffer
            auto [ec1, n1] = co_await m_ref.read_some(capy::make_buffer(buf));
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(std::string_view(buf, n1), "staged_read_data");

            // Mocket write validates against expect buffer
            auto [ec2, n2] = co_await m_ref.write_some(
                capy::const_buffer("expected_write", 14));
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(n2, 14u);
        };
        capy::run_async(ioc.get_executor())(task(m));

        ioc.run();
        ioc.restart();

        // All staged data should be consumed
        BOOST_TEST(!m.verify());
        m.close();
        peer.close();
    }

    void testCloseWithUnconsumedData()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f));

        // Set expectation that won't be fulfilled
        m.expect("never_written");

        // Verification fails because expect_ is not empty
        auto ec = m.verify();
        BOOST_TEST(ec == capy::error::test_failure);
        m.close();

        peer.close();
    }

    void testCloseWithUnconsumedProvide()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f));

        // Stage data that won't be consumed
        m.provide("never_read");

        // Verification fails because provide_ is not empty
        auto ec = m.verify();
        BOOST_TEST(ec == capy::error::test_failure);
        m.close();

        peer.close();
    }

    void testPassthrough()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f));

        // Test passthrough when provide/expect buffers are empty
        auto task = [](mocket& m_ref, tcp_socket& peer_ref) -> capy::task<> {
            char buf[32] = {};

            // Write from mocket, read from peer
            auto [ec1, n1] =
                co_await m_ref.write_some(capy::const_buffer("hello", 5));
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(n1, 5u);

            auto [ec2, n2] =
                co_await peer_ref.read_some(capy::make_buffer(buf));
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(n2, 5u);
            BOOST_TEST_EQ(std::string_view(buf, n2), "hello");

            // Write from peer, read from mocket
            auto [ec3, n3] =
                co_await peer_ref.write_some(capy::const_buffer("world", 5));
            BOOST_TEST(!ec3);
            BOOST_TEST_EQ(n3, 5u);

            auto [ec4, n4] = co_await m_ref.read_some(capy::make_buffer(buf));
            BOOST_TEST(!ec4);
            BOOST_TEST_EQ(n4, 5u);
            BOOST_TEST_EQ(std::string_view(buf, n4), "world");
        };
        capy::run_async(ioc.get_executor())(task(m, peer));

        ioc.run();

        BOOST_TEST(!m.verify());
        m.close();
        peer.close();
    }

    // max_read_size_ and max_write_size_ must cap socket passthrough
    // transfers, not only provide()/expect() buffers.
    void testPassthroughMaxReadWriteSize()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f, 3, 4));

        auto task = [](mocket& m_ref, tcp_socket& peer_ref) -> capy::task<> {
            auto [wec, wn] =
                co_await m_ref.write_some(capy::const_buffer("abcdefghij", 10));
            BOOST_TEST(!wec);
            BOOST_TEST_LE(wn, 4u);
            BOOST_TEST_GT(wn, 0u);

            char rbuf[32]{};
            auto [rec, rn] =
                co_await peer_ref.read_some(capy::make_buffer(rbuf));
            BOOST_TEST(!rec);
            BOOST_TEST_EQ(rn, wn);
            BOOST_TEST_EQ(
                std::string_view(rbuf, rn), std::string_view("abcdefghij", wn));

            auto [pwec, pwn] = co_await peer_ref.write_some(
                capy::const_buffer("0123456789", 10));
            BOOST_TEST(!pwec);
            BOOST_TEST_EQ(pwn, 10u);

            std::string received;
            while (received.size() < 10)
            {
                char chunk[32]{};
                auto [ec, n] =
                    co_await m_ref.read_some(capy::make_buffer(chunk));
                BOOST_TEST(!ec);
                BOOST_TEST_LE(n, 3u);
                BOOST_TEST_GT(n, 0u);
                received.append(chunk, n);
            }
            BOOST_TEST_EQ(received, "0123456789");
        };
        capy::run_async(ioc.get_executor())(task(m, peer));

        ioc.run();

        BOOST_TEST(!m.verify());
        m.close();
        peer.close();
    }

    // WriteStream contract: n reports what was actually transferred.
    // A write longer than the remaining expect script is a partial
    // write of the validated prefix — the surplus is neither consumed
    // nor silently dropped.
    void testExpectShorterThanWrite()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f));
        m.expect("ab");

        auto task = [](mocket& m_ref) -> capy::task<> {
            auto [ec, n] =
                co_await m_ref.write_some(capy::const_buffer("abcdefghij", 10));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 2u);
        };
        capy::run_async(ioc.get_executor())(task(m));

        ioc.run();
        ioc.restart();

        BOOST_TEST(!m.verify());
        m.close();
        peer.close();
    }

    // Stream cancellation contract: a pre-stopped token short-circuits
    // with canceled and performs no I/O — staged provide/expect data
    // stays untouched.
    void testPreStoppedTokenShortCircuits()
    {
        io_context ioc;
        capy::test::fuse f;

        auto [m, peer] = must(make_mocket_pair(ioc, f));
        m.provide("data");
        m.expect("xx");

        std::stop_source ss;
        ss.request_stop();

        std::error_code rec, wec;
        std::size_t rn = 99, wn = 99;
        bool done = false;

        auto task = [&]() -> capy::task<> {
            char buf[8];
            auto [e1, n1] =
                co_await m.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            rec           = e1;
            rn            = n1;
            auto [e2, n2] = co_await m.write_some(capy::const_buffer("xx", 2));
            wec           = e2;
            wn            = n2;
            done          = true;
        };
        capy::run_async(ioc.get_executor(), ss.get_token())(task());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(rec == capy::cond::canceled);
        BOOST_TEST_EQ(rn, 0u);
        BOOST_TEST(wec == capy::cond::canceled);
        BOOST_TEST_EQ(wn, 0u);
        // Staged data untouched: verify() reports the leftovers.
        BOOST_TEST(m.verify());
        m.close();
        peer.close();
    }

    // The pair's setup runs on the context, so a context stopped
    // beforehand must not leave it queued after the call returns.
    void testStoppedContext()
    {
        io_context ioc;
        capy::test::fuse f;
        ioc.stop();

        auto [ec, m, peer] = make_mocket_pair(ioc, f);
        BOOST_TEST(!ec);
        BOOST_TEST(m.is_open());
        BOOST_TEST(peer.is_open());
        m.close();
        peer.close();

        ioc.restart();
        ioc.run();
    }

    void run()
    {
        testProvideExpect();
        testCloseWithUnconsumedData();
        testCloseWithUnconsumedProvide();
        testPassthrough();
        testPassthroughMaxReadWriteSize();
        testExpectShorterThanWrite();
        testPreStoppedTokenShortCircuits();
        testStoppedContext();
    }
};

TEST_SUITE(mocket_test, "boost.corosio.mocket");

template<auto Backend>
struct native_mocket_test
{
    void testNativeProvideExpect()
    {
        using socket_type   = native_tcp_socket<Backend>;
        using acceptor_type = native_tcp_acceptor<Backend>;
        using mocket_type   = basic_mocket<socket_type>;

        io_context ioc(Backend);
        capy::test::fuse f;

        auto [m, peer] =
            must(make_mocket_pair<socket_type, acceptor_type>(ioc, f));
        BOOST_TEST(m.is_open());
        BOOST_TEST(peer.is_open());

        m.provide("native_data");
        m.expect("native_write");

        auto task = [](mocket_type& m_ref) -> capy::task<> {
            char buf[32] = {};

            auto [ec1, n1] = co_await m_ref.read_some(capy::make_buffer(buf));
            BOOST_TEST(!ec1);
            BOOST_TEST_EQ(std::string_view(buf, n1), "native_data");

            auto [ec2, n2] = co_await m_ref.write_some(
                capy::const_buffer("native_write", 12));
            BOOST_TEST(!ec2);
            BOOST_TEST_EQ(n2, 12u);
        };
        capy::run_async(ioc.get_executor())(task(m));

        ioc.run();
        ioc.restart();

        BOOST_TEST(!m.verify());
        m.close();
        peer.close();
    }

    void run()
    {
        testNativeProvideExpect();
    }
};

COROSIO_BACKEND_TESTS(native_mocket_test, "boost.corosio.mocket.native");

} // namespace boost::corosio::test
