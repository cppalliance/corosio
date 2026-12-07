//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/local_datagram_socket.hpp>

#include <boost/corosio/detail/platform.hpp>

// AF_UNIX SOCK_DGRAM is POSIX-only in practice. Windows added AF_UNIX
// in Win10 1803 but never SOCK_DGRAM over it, so WSASocket fails on
// the very first open() and every test in this file would throw.
// Keep the entire suite POSIX-gated until Windows kernel support lands.
#if BOOST_COROSIO_POSIX

#include <boost/corosio/delay.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/socket_option.hpp>
#include "temp_path.hpp"
#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct local_datagram_socket_test
{
    void testConstruction()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testOpen()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        BOOST_TEST(!sock.open());
        BOOST_TEST_EQ(sock.is_open(), true);

        sock.close();
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testMove()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc);
        BOOST_TEST(!s1.open());
        BOOST_TEST_EQ(s1.is_open(), true);

        local_datagram_socket s2(std::move(s1));
        BOOST_TEST_EQ(s2.is_open(), true);
        BOOST_TEST_EQ(s1.is_open(), false);
    }

    // connect() opens a closed socket before setting the default peer.
    void testConnectAutoOpen()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        test::temp_socket_dir tmp;
        auto path = tmp.path();

        local_datagram_socket peer(ioc);
        BOOST_TEST(!peer.open());
        BOOST_TEST(!peer.bind(test::must(make_local_endpoint(path))));

        local_datagram_socket sender(ioc); // left closed on purpose
        std::error_code cec;
        bool done = false;
        auto task = [&]() -> capy::task<> {
            auto [ec] =
                co_await sender.connect(test::must(make_local_endpoint(path)));
            cec       = ec;
            done      = true;
        };
        capy::run_async(ex)(task());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(sender.is_open()); // connect() opened it
        BOOST_TEST(!cec);
    }

    void testSendRecvConnected()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        auto ex = ioc.get_executor();

        char const msg[] = "dgram test";
        char buf[64]     = {};
        std::error_code send_ec, recv_ec;
        std::size_t sent = 0, recvd = 0;
        bool send_done = false, recv_done = false;

        capy::run_async(ex)(
            [](local_datagram_socket& s, char const* data, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out,
               bool& done) -> capy::task<> {
                auto [ec, n] = co_await s.send(capy::const_buffer(data, len));
                ec_out       = ec;
                n_out        = n;
                done         = true;
            }(s1, msg, std::strlen(msg), send_ec, sent, send_done));

        capy::run_async(ex)(
            [](local_datagram_socket& s, char* data, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out,
               bool& done) -> capy::task<> {
                auto [ec, n] = co_await s.recv(capy::mutable_buffer(data, len));
                ec_out       = ec;
                n_out        = n;
                done         = true;
            }(s2, buf, sizeof(buf), recv_ec, recvd, recv_done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(send_done, true);
        BOOST_TEST_EQ(!send_ec, true);
        BOOST_TEST_EQ(sent, std::strlen(msg));
        BOOST_TEST_EQ(recv_done, true);
        BOOST_TEST_EQ(!recv_ec, true);
        BOOST_TEST_EQ(recvd, std::strlen(msg));
        BOOST_TEST_EQ(std::string(buf, recvd), std::string(msg));
    }

    void testExplicitBind()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        BOOST_TEST(!sock.open());

        test::temp_socket_dir tmp;
        auto path = tmp.path();
        auto ec   = sock.bind(test::must(make_local_endpoint(path)));
        BOOST_TEST_EQ(!ec, true);
    }

    void testSendToRecvFrom()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        test::temp_socket_dir tmp1;
        test::temp_socket_dir tmp2;
        auto path1 = tmp1.path();
        auto path2 = tmp2.path();

        local_datagram_socket s1(ioc);
        local_datagram_socket s2(ioc);
        BOOST_TEST(!s1.open());
        BOOST_TEST(!s2.open());

        auto ec1 = s1.bind(test::must(make_local_endpoint(path1)));
        auto ec2 = s2.bind(test::must(make_local_endpoint(path2)));
        BOOST_TEST_EQ(!ec1, true);
        BOOST_TEST_EQ(!ec2, true);

        char const msg[] = "sendto test";
        char buf[64]     = {};
        std::error_code send_ec, recv_ec;
        std::size_t sent = 0, recvd = 0;
        bool send_done = false, recv_done = false;
        local_endpoint source;

        capy::run_async(ex)(
            [](local_datagram_socket& s, char const* data, std::size_t len,
               local_endpoint dest, std::error_code& ec_out, std::size_t& n_out,
               bool& done) -> capy::task<> {
                auto [ec, n] =
                    co_await s.send_to(capy::const_buffer(data, len), dest);
                ec_out = ec;
                n_out  = n;
                done   = true;
            }(s1, msg, std::strlen(msg), test::must(make_local_endpoint(path2)),
                           send_ec, sent, send_done));

        capy::run_async(ex)(
            [](local_datagram_socket& s, char* data, std::size_t len,
               local_endpoint& source_out, std::error_code& ec_out,
               std::size_t& n_out, bool& done) -> capy::task<> {
                auto [ec, n] = co_await s.recv_from(
                    capy::mutable_buffer(data, len), source_out);
                ec_out = ec;
                n_out  = n;
                done   = true;
            }(s2, buf, sizeof(buf), source, recv_ec, recvd, recv_done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(send_done, true);
        BOOST_TEST_EQ(!send_ec, true);
        BOOST_TEST_EQ(sent, std::strlen(msg));
        BOOST_TEST_EQ(recv_done, true);
        BOOST_TEST_EQ(!recv_ec, true);
        BOOST_TEST_EQ(recvd, std::strlen(msg));
        BOOST_TEST_EQ(std::string(buf, recvd), std::string(msg));

        // Source endpoint should be the sender's bound path
        BOOST_TEST_EQ(source.path(), path1);
    }

    void testBindFailure()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        BOOST_TEST(!sock.open());

        // Bind to a path under a nonexistent directory
        auto ec = sock.bind(
            test::must(
                make_local_endpoint("/tmp/nonexistent_dir_corosio/sock")));
        BOOST_TEST_EQ(!!ec, true);
    }

    void testDatagramBoundary()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");
        auto ex = ioc.get_executor();

        // Send two messages of different sizes, verify they
        // arrive as distinct datagrams (not merged like a stream).
        // Use a single coroutine per socket to avoid concurrent
        // same-type operations (documented as unsafe).
        char const msg1[] = "short";
        char const msg2[] = "a longer message";
        char buf1[64]     = {};
        char buf2[64]     = {};
        std::error_code send_ec1, send_ec2, recv_ec1, recv_ec2;
        std::size_t sent1 = 0, sent2 = 0, recvd1 = 0, recvd2 = 0;
        bool done = false;

        capy::run_async(ex)(
            [](local_datagram_socket& sender, local_datagram_socket& receiver,
               char const* m1, std::size_t m1_len, char const* m2,
               std::size_t m2_len, char* b1, std::size_t b1_len, char* b2,
               std::size_t b2_len, std::error_code& se1, std::size_t& sn1,
               std::error_code& se2, std::size_t& sn2, std::error_code& re1,
               std::size_t& rn1, std::error_code& re2, std::size_t& rn2,
               bool& d) -> capy::task<> {
                // Send both messages sequentially
                {
                    auto [ec, n] =
                        co_await sender.send(capy::const_buffer(m1, m1_len));
                    se1 = ec;
                    sn1 = n;
                }
                {
                    auto [ec, n] =
                        co_await sender.send(capy::const_buffer(m2, m2_len));
                    se2 = ec;
                    sn2 = n;
                }
                // Receive both messages sequentially
                {
                    auto [ec, n] = co_await receiver.recv(
                        capy::mutable_buffer(b1, b1_len));
                    re1 = ec;
                    rn1 = n;
                }
                {
                    auto [ec, n] = co_await receiver.recv(
                        capy::mutable_buffer(b2, b2_len));
                    re2 = ec;
                    rn2 = n;
                }
                d = true;
            }(s1, s2, msg1, std::strlen(msg1), msg2, std::strlen(msg2), buf1,
                        sizeof(buf1), buf2, sizeof(buf2), send_ec1, sent1,
                        send_ec2, sent2, recv_ec1, recvd1, recv_ec2, recvd2,
                        done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(done, true);
        BOOST_TEST_EQ(!send_ec1, true);
        BOOST_TEST_EQ(!send_ec2, true);
        BOOST_TEST_EQ(!recv_ec1, true);
        BOOST_TEST_EQ(!recv_ec2, true);

        // Each recv returns exactly one datagram -- not a merged stream
        BOOST_TEST_EQ(recvd1, std::strlen(msg1));
        BOOST_TEST_EQ(recvd2, std::strlen(msg2));
        BOOST_TEST_EQ(std::string(buf1, recvd1), std::string(msg1));
        BOOST_TEST_EQ(std::string(buf2, recvd2), std::string(msg2));
    }

#ifdef __linux__
    void testAbstractSocket()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Abstract socket: null byte prefix, no filesystem entry. The
        // abstract namespace is global per network namespace, so the
        // .epoll/.select/.uring variants -- separate processes run
        // concurrently by `ctest --parallel` -- must not share a name, or
        // they race to bind it and the loser gets EADDRINUSE. The pid makes
        // each process's names unique; abstract names are released on close,
        // so a reused pid from an exited run cannot clash.
        auto const tag =
            "corosio_test_abstract_dgram_" + std::to_string(::getpid());
        std::string abs_path1(1, '\0');
        abs_path1 += tag + "_1";
        std::string abs_path2(1, '\0');
        abs_path2 += tag + "_2";

        local_datagram_socket s1(ioc);
        local_datagram_socket s2(ioc);
        BOOST_TEST(!s1.open());
        BOOST_TEST(!s2.open());

        auto ec1 = s1.bind(test::must(make_local_endpoint(abs_path1)));
        auto ec2 = s2.bind(test::must(make_local_endpoint(abs_path2)));
        BOOST_TEST_EQ(!ec1, true);
        BOOST_TEST_EQ(!ec2, true);

        char const msg[] = "abstract dgram";
        char buf[64]     = {};
        std::error_code send_ec, recv_ec;
        std::size_t sent = 0, recvd = 0;
        bool send_done = false, recv_done = false;
        local_endpoint source;

        capy::run_async(ex)(
            [](local_datagram_socket& s, char const* data, std::size_t len,
               local_endpoint dest, std::error_code& ec_out, std::size_t& n_out,
               bool& done) -> capy::task<> {
                auto [ec, n] =
                    co_await s.send_to(capy::const_buffer(data, len), dest);
                ec_out = ec;
                n_out  = n;
                done   = true;
            }(s1, msg, std::strlen(msg),
                           test::must(make_local_endpoint(abs_path2)), send_ec,
                           sent, send_done));

        capy::run_async(ex)(
            [](local_datagram_socket& s, char* data, std::size_t len,
               local_endpoint& source_out, std::error_code& ec_out,
               std::size_t& n_out, bool& done) -> capy::task<> {
                auto [ec, n] = co_await s.recv_from(
                    capy::mutable_buffer(data, len), source_out);
                ec_out = ec;
                n_out  = n;
                done   = true;
            }(s2, buf, sizeof(buf), source, recv_ec, recvd, recv_done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(send_done, true);
        BOOST_TEST_EQ(!send_ec, true);
        BOOST_TEST_EQ(recv_done, true);
        BOOST_TEST_EQ(!recv_ec, true);
        BOOST_TEST_EQ(recvd, std::strlen(msg));
        BOOST_TEST_EQ(std::string(buf, recvd), std::string(msg));

        // Source should be the sender's abstract path
        BOOST_TEST_EQ(source.path(), abs_path1);
        BOOST_TEST_EQ(source.is_abstract(), true);
    }
#endif // __linux__

    void testRecvPeek()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");
        auto ex = ioc.get_executor();

        // Send a message, peek at it, then consume it.
        // Peek should not remove the message from the queue.
        char const msg[] = "peek test";
        char buf1[64]    = {};
        char buf2[64]    = {};
        std::error_code se, re1, re2;
        std::size_t sn = 0, rn1 = 0, rn2 = 0;
        bool done = false;

        capy::run_async(ex)(
            [](local_datagram_socket& sender, local_datagram_socket& receiver,
               char const* data, std::size_t len, char* b1, std::size_t b1_len,
               char* b2, std::size_t b2_len, std::error_code& se_out,
               std::size_t& sn_out, std::error_code& re1_out,
               std::size_t& rn1_out, std::error_code& re2_out,
               std::size_t& rn2_out, bool& d) -> capy::task<> {
                {
                    auto [ec, n] =
                        co_await sender.send(capy::const_buffer(data, len));
                    se_out = ec;
                    sn_out = n;
                }
                // Peek -- should not consume
                {
                    auto [ec, n] = co_await receiver.recv(
                        capy::mutable_buffer(b1, b1_len), message_flags::peek);
                    re1_out = ec;
                    rn1_out = n;
                }
                // Normal recv -- should get same data
                {
                    auto [ec, n] = co_await receiver.recv(
                        capy::mutable_buffer(b2, b2_len));
                    re2_out = ec;
                    rn2_out = n;
                }
                d = true;
            }(s1, s2, msg, std::strlen(msg), buf1, sizeof(buf1), buf2,
                                              sizeof(buf2), se, sn, re1, rn1,
                                              re2, rn2, done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(done, true);
        BOOST_TEST_EQ(!se, true);
        BOOST_TEST_EQ(!re1, true);
        BOOST_TEST_EQ(!re2, true);

        // Both reads should return the same data
        BOOST_TEST_EQ(rn1, std::strlen(msg));
        BOOST_TEST_EQ(rn2, std::strlen(msg));
        BOOST_TEST_EQ(std::string(buf1, rn1), std::string(msg));
        BOOST_TEST_EQ(std::string(buf2, rn2), std::string(msg));
    }

    void testRecvFromPeek()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        test::temp_socket_dir tmp1;
        test::temp_socket_dir tmp2;
        auto path1 = tmp1.path();
        auto path2 = tmp2.path();

        local_datagram_socket s1(ioc);
        local_datagram_socket s2(ioc);
        BOOST_TEST(!s1.open());
        BOOST_TEST(!s2.open());

        auto ec1 = s1.bind(test::must(make_local_endpoint(path1)));
        auto ec2 = s2.bind(test::must(make_local_endpoint(path2)));
        BOOST_TEST_EQ(!ec1, true);
        BOOST_TEST_EQ(!ec2, true);

        // Send a message via send_to, peek with recv_from, then
        // consume with recv_from. Exercises the connectionless
        // recv_from path with message_flags::peek.
        char const msg[] = "recv_from peek";
        char buf1[64]    = {};
        char buf2[64]    = {};
        std::error_code se, re1, re2;
        std::size_t sn = 0, rn1 = 0, rn2 = 0;
        local_endpoint src1, src2;
        bool done = false;

        capy::run_async(ex)(
            [](local_datagram_socket& sender, local_datagram_socket& receiver,
               char const* data, std::size_t len, local_endpoint dest, char* b1,
               std::size_t b1_len, char* b2, std::size_t b2_len,
               std::error_code& se_out, std::size_t& sn_out,
               std::error_code& re1_out, std::size_t& rn1_out,
               local_endpoint& src1_out, std::error_code& re2_out,
               std::size_t& rn2_out, local_endpoint& src2_out,
               bool& d) -> capy::task<> {
                {
                    auto [ec, n] = co_await sender.send_to(
                        capy::const_buffer(data, len), dest);
                    se_out = ec;
                    sn_out = n;
                }
                // Peek via recv_from -- should not consume
                {
                    auto [ec, n] = co_await receiver.recv_from(
                        capy::mutable_buffer(b1, b1_len), src1_out,
                        message_flags::peek);
                    re1_out = ec;
                    rn1_out = n;
                }
                // Normal recv_from -- should get same data
                {
                    auto [ec, n] = co_await receiver.recv_from(
                        capy::mutable_buffer(b2, b2_len), src2_out);
                    re2_out = ec;
                    rn2_out = n;
                }
                d = true;
            }(s1, s2, msg, std::strlen(msg),
                        test::must(make_local_endpoint(path2)), buf1,
                        sizeof(buf1), buf2, sizeof(buf2), se, sn, re1, rn1,
                        src1, re2, rn2, src2, done));

        ioc.run();
        ioc.restart();

        BOOST_TEST_EQ(done, true);
        BOOST_TEST_EQ(!se, true);
        BOOST_TEST_EQ(!re1, true);
        BOOST_TEST_EQ(!re2, true);

        // Both reads should return the same data
        BOOST_TEST_EQ(rn1, std::strlen(msg));
        BOOST_TEST_EQ(rn2, std::strlen(msg));
        BOOST_TEST_EQ(std::string(buf1, rn1), std::string(msg));
        BOOST_TEST_EQ(std::string(buf2, rn2), std::string(msg));

        // Source should be the sender's bound path
        BOOST_TEST_EQ(src1.path(), path1);
        BOOST_TEST_EQ(src2.path(), path1);
    }

    void testMoveAssign()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc);
        local_datagram_socket s2(ioc);
        BOOST_TEST(!s1.open());
        BOOST_TEST_EQ(s1.is_open(), true);

        s2 = std::move(s1);
        BOOST_TEST_EQ(s2.is_open(), true);
        BOOST_TEST_EQ(s1.is_open(), false);
    }

    void testCancelOnClosed()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        // cancel() on a closed socket is a no-op (early return).
        sock.cancel();
        BOOST_TEST_EQ(sock.is_open(), false);
    }

    void testNativeHandleClosed()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        BOOST_TEST_EQ(sock.native_handle() < 0, true);

        BOOST_TEST(!sock.open());
        BOOST_TEST(sock.native_handle() >= 0);
    }

    void testEndpointsClosed()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        BOOST_TEST_EQ(sock.local_endpoint().empty(), true);
        BOOST_TEST_EQ(sock.remote_endpoint().empty(), true);
    }

    void testEndpointsBound()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        BOOST_TEST(!sock.open());

        test::temp_socket_dir tmp;
        auto path = tmp.path();
        auto ec   = sock.bind(test::must(make_local_endpoint(path)));
        BOOST_TEST_EQ(!ec, true);

        BOOST_TEST_EQ(sock.local_endpoint().path(), path);
        BOOST_TEST_EQ(sock.remote_endpoint().empty(), true);
    }

    void testShutdown()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        BOOST_TEST(!s1.shutdown(shutdown_send));
        BOOST_TEST(!s2.shutdown(shutdown_send));

        // Closed socket reports bad_file_descriptor
        local_datagram_socket closed(ioc);
        BOOST_TEST(
            closed.shutdown(shutdown_send) == std::errc::bad_file_descriptor);
    }

    void testBindClosed()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        BOOST_TEST(
            sock.bind(test::must(make_local_endpoint("/tmp/never"))) ==
            std::errc::bad_file_descriptor);
    }

    void testReleaseClosedFails()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        auto [ec, h] = sock.release();
        BOOST_TEST(ec == std::errc::bad_file_descriptor);
        BOOST_TEST(h == detail::invalid_native_handle);
    }

    void testAvailableClosedFails()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        auto [ec, n] = sock.available();
        BOOST_TEST(ec == std::errc::bad_file_descriptor);
        BOOST_TEST_EQ(n, 0u);
    }

    void testAvailable()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        // Send a datagram, then check available on the receive side
        auto ex          = ioc.get_executor();
        char const msg[] = "hello";
        bool done        = false;
        capy::run_async(ex)(
            [](local_datagram_socket& s, char const* m, std::size_t n,
               bool& d) -> capy::task<> {
                std::ignore = co_await s.send(capy::const_buffer(m, n));
                d           = true;
            }(s1, msg, std::strlen(msg), done));

        ioc.run();
        ioc.restart();

        BOOST_TEST(done);
        auto [avail_ec, avail] = s2.available();
        BOOST_TEST(!avail_ec);
        BOOST_TEST(avail >= std::strlen(msg));
    }

    // assign() over an open socket is refused and leaves its pending
    // operations undisturbed.
    void testAssignOverOpenKeepsPending()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket d1(ioc), d2(ioc);
        BOOST_TEST(!connect_pair(d1, d2));
        auto held = d1.native_handle();

        int fds[2];
        BOOST_TEST(::socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);

        bool recv_done = false;
        std::error_code recv_ec;
        std::size_t recv_n = 0;
        auto reader = [&]() -> capy::task<> {
            char buf[8];
            auto [ec, n] =
                co_await d1.recv(capy::mutable_buffer(buf, sizeof(buf)));
            recv_ec   = ec;
            recv_n    = n;
            recv_done = true;
        };
        auto assigner = [&]() -> capy::task<> {
            BOOST_TEST(
                d1.assign(static_cast<native_handle_type>(fds[0])) ==
                error::already_open);
            BOOST_TEST_EQ(recv_done, false);
            BOOST_TEST(d1.native_handle() == held);
            [[maybe_unused]] auto [ec, n] =
                co_await d2.send(capy::const_buffer("go", 2));
            BOOST_TEST(!ec);
        };
        capy::run_async(ex)(reader());
        capy::run_async(ex)(assigner());
        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(!recv_ec);
        BOOST_TEST_EQ(recv_n, 2u);

        ::close(fds[0]);
        ::close(fds[1]);
    }

    // Backend validation, not just the front-end guard: a bad fd must
    // be rejected on every backend.
    void testAssignBadFdThrows()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        BOOST_TEST(
            sock.assign((native_handle_type)-1) ==
            std::errc::bad_file_descriptor);
        BOOST_TEST(!sock.is_open());
    }

    // A rejected fd must remain owned and usable by the caller
    // (validation happens before any state is touched).
    void testAssignRejectedFdStaysOpen()
    {
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);
        int fds[2];
        BOOST_TEST(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        BOOST_TEST(
            sock.assign((native_handle_type)fds[0]) ==
            std::errc::wrong_protocol_type);
        BOOST_TEST(::fcntl(fds[0], F_GETFD) >= 0);
        BOOST_TEST(!sock.is_open());
        ::close(fds[0]);
        ::close(fds[1]);
    }

    void testRelease()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");
        BOOST_TEST(s1.is_open());

        auto [rec, fd] = s1.release();
        BOOST_TEST(!rec);
        BOOST_TEST(fd >= 0);
        BOOST_TEST_EQ(s1.is_open(), false);
        ::close(fd);
    }

    void testOptionErrors()
    {
        io_context ioc(Backend);

        // Closed socket: option access reports bad_file_descriptor
        local_datagram_socket closed(ioc);
        BOOST_TEST(
            closed.set_option(socket_option::send_buffer_size(4096)) ==
            std::errc::bad_file_descriptor);
        auto [get_ec, get_opt] =
            closed.get_option<socket_option::send_buffer_size>();
        BOOST_TEST(get_ec == std::errc::bad_file_descriptor);
        BOOST_TEST_EQ(get_opt.value(), 0);

        // Open socket: a TCP-level option on an AF_UNIX socket fails
        // with a genuine (platform-specific) error code
        local_datagram_socket sock(ioc);
        BOOST_TEST(!sock.open());
        auto const set_ec = sock.set_option(socket_option::no_delay(true));
        BOOST_TEST(bool(set_ec));

        auto [sock_get_ec, sock_get_opt] =
            sock.get_option<socket_option::no_delay>();
        BOOST_TEST(bool(sock_get_ec));
        BOOST_TEST(!sock_get_opt.value());
        sock.close();
    }

    void testClosedOpsComplete()
    {
        // Datagram operations on a closed socket complete with
        // bad_file_descriptor instead of throwing.
        io_context ioc(Backend);
        local_datagram_socket sock(ioc);

        bool done = false;
        auto task = [&]() -> capy::task<> {
            char const m[] = "x";
            char buf[1];
            local_endpoint src;

            auto [e1, n1] = co_await sock.send(capy::const_buffer(m, 1));
            BOOST_TEST(e1 == std::errc::bad_file_descriptor);

            auto [e2, n2] = co_await sock.send_to(
                capy::const_buffer(m, 1),
                test::must(make_local_endpoint("/tmp/x")));
            BOOST_TEST(e2 == std::errc::bad_file_descriptor);

            auto [e3, n3] = co_await sock.recv(capy::mutable_buffer(buf, 1));
            BOOST_TEST(e3 == std::errc::bad_file_descriptor);

            auto [e4, n4] =
                co_await sock.recv_from(capy::mutable_buffer(buf, 1), src);
            BOOST_TEST(e4 == std::errc::bad_file_descriptor);
            done = true;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(done);
    }

    void testCancelPendingRecv()
    {
        io_context ioc(Backend);
        [[maybe_unused]] local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        auto ex = ioc.get_executor();
        std::error_code recv_ec;
        bool recv_done = false;

        capy::run_async(ex)(
            [](local_datagram_socket& s, std::error_code& ec_out,
               bool& done) -> capy::task<> {
                char buf[8];
                [[maybe_unused]] auto [ec, n] =
                    co_await s.recv(capy::mutable_buffer(buf, sizeof(buf)));
                ec_out = ec;
                done   = true;
            }(s2, recv_ec, recv_done));

        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            s2.cancel();
        };
        capy::run_async(ex)(canceller());

        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(recv_ec == capy::cond::canceled);
    }

    // Destroy the io_context with a receive completion already queued.
    // Both sockets have a datagram waiting while the receives are
    // parked, so the one handler the loop dispatches leaves the other
    // completion for the scheduler's shutdown to drain.
    void testDestroyWithQueuedReceive()
    {
        int resumed        = 0;
        int before_destroy = 0;
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();
            local_datagram_socket a1(ioc), b1(ioc), a2(ioc), b2(ioc);
            if (auto ec = connect_pair(a1, b1))
                throw std::system_error(ec, "connect_pair");
            if (auto ec = connect_pair(a2, b2))
                throw std::system_error(ec, "connect_pair");

            char buf1[8], buf2[8];
            local_endpoint from1, from2;
            auto reader = [&](local_datagram_socket& s, char* p,
                              local_endpoint& from) -> capy::task<> {
                std::ignore =
                    co_await s.recv_from(capy::mutable_buffer(p, 8), from);
                ++resumed;
            };
            capy::run_async(ex)(reader(a1, buf1, from1));
            capy::run_async(ex)(reader(a2, buf2, from2));
            std::ignore = ioc.run_one();
            std::ignore = ioc.run_one();

            BOOST_TEST(::send(b1.native_handle(), "x", 1, 0) == 1);
            BOOST_TEST(::send(b2.native_handle(), "x", 1, 0) == 1);

            std::ignore    = ioc.run_one();
            before_destroy = resumed;
        }
        BOOST_TEST(before_destroy < 2);
        BOOST_TEST_EQ(resumed, before_destroy);
    }

    void testSendToMissingPathReportsError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        test::temp_socket_dir tmp;

        local_datagram_socket d(ioc);
        BOOST_TEST(!d.open());

        std::error_code sec;
        auto task = [&]() -> capy::task<> {
            auto [ec, n] = co_await d.send_to(
                capy::const_buffer("x", 1),
                test::must(make_local_endpoint(tmp.path())));
            std::ignore = n;
            sec         = ec;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(!!sec);
    }

    void testWaitWriteReady()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket d1(ioc), d2(ioc);
        BOOST_TEST(!connect_pair(d1, d2));

        std::error_code wec = std::make_error_code(std::errc::io_error);
        auto task           = [&]() -> capy::task<> {
            auto [ec] = co_await d1.wait(wait_type::write);
            wec       = ec;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(!wec);
    }

    void testZeroByteDatagram()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Unconnected: 0-byte send_to is transmitted, and 0-byte recv_from
        // dequeues the datagram and captures the sender's endpoint.
        {
            test::temp_socket_dir p1, p2;
            auto ep1      = test::must(make_local_endpoint(p1.path()));
            auto ep2      = test::must(make_local_endpoint(p2.path()));
            auto sentinel = test::must(make_local_endpoint("/tmp/corosio_sentinel"));

            local_datagram_socket sender(ioc), receiver(ioc);
            BOOST_TEST(!sender.open());
            BOOST_TEST(!receiver.open());
            BOOST_TEST(!sender.bind(ep1));
            BOOST_TEST(!receiver.bind(ep2));

            std::error_code s1_ec, s2_ec, r1_ec, r2_ec, r3_ec, r4_ec;
            std::size_t s1_n = 99, s2_n = 99, r1_n = 99, r2_n = 99, r3_n = 99,
                        r4_n = 99;
            local_endpoint r1_src = sentinel;
            local_endpoint r2_src = sentinel;
            local_endpoint r3_src = sentinel;
            local_endpoint r4_src = sentinel;
            char buf1[8]          = {};
            char buf2[8]          = {};

            auto task = [&]() -> capy::task<> {
                auto [e1, n1] =
                    co_await sender.send_to(capy::const_buffer(nullptr, 0), ep2);
                s1_ec = e1;
                s1_n  = n1;
                auto [e2, n2] =
                    co_await sender.send_to(capy::const_buffer("ok", 2), ep2);
                s2_ec = e2;
                s2_n  = n2;

                auto [re1, rn1] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf1, sizeof(buf1)), r1_src);
                r1_ec = re1;
                r1_n  = rn1;
                if (re1 || rn1 != 0)
                    co_return;
                auto [re2, rn2] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf1, sizeof(buf1)), r2_src);
                r2_ec = re2;
                r2_n  = rn2;

                std::ignore =
                    co_await sender.send_to(capy::const_buffer(nullptr, 0), ep2);
                std::ignore =
                    co_await sender.send_to(capy::const_buffer("hi", 2), ep2);

                auto [re3, rn3] = co_await receiver.recv_from(
                    capy::mutable_buffer(nullptr, 0), r3_src);
                r3_ec = re3;
                r3_n  = rn3;
                auto [re4, rn4] = co_await receiver.recv_from(
                    capy::mutable_buffer(buf2, sizeof(buf2)), r4_src);
                r4_ec = re4;
                r4_n  = rn4;
            };

            capy::run_async(ex)(task());
            ioc.run();
            ioc.restart();

            BOOST_TEST(!s1_ec);
            BOOST_TEST_EQ(s1_n, 0u);
            BOOST_TEST(!s2_ec);
            BOOST_TEST_EQ(s2_n, 2u);
            BOOST_TEST(!r1_ec);
            BOOST_TEST_EQ(r1_n, 0u);
            BOOST_TEST_EQ(r1_src, ep1);
            BOOST_TEST(!r2_ec);
            BOOST_TEST_EQ(r2_n, 2u);
            BOOST_TEST_EQ(r2_src, ep1);
            BOOST_TEST(std::memcmp(buf1, "ok", 2) == 0);
            BOOST_TEST(!r3_ec);
            BOOST_TEST_EQ(r3_n, 0u);
            BOOST_TEST_EQ(r3_src, ep1);
            BOOST_TEST(!r4_ec);
            BOOST_TEST_EQ(r4_n, 2u);
            BOOST_TEST_EQ(r4_src, ep1);
            BOOST_TEST(std::memcmp(buf2, "hi", 2) == 0);
        }

        // Connected: 0-byte send is transmitted, and 0-byte recv dequeues it.
        {
            local_datagram_socket s1(ioc), s2(ioc);
            if (auto ec = connect_pair(s1, s2))
                throw std::system_error(ec, "connect_pair");

            std::error_code r1_ec, r2_ec, r3_ec, r4_ec;
            std::size_t r1_n = 99, r2_n = 99, r3_n = 99, r4_n = 99;
            char buf1[8] = {};
            char buf2[8] = {};

            auto task = [&]() -> capy::task<> {
                std::ignore = co_await s1.send(capy::const_buffer(nullptr, 0));
                std::ignore = co_await s1.send(capy::const_buffer("ab", 2));

                auto [e1, n1] =
                    co_await s2.recv(capy::mutable_buffer(buf1, sizeof(buf1)));
                r1_ec = e1;
                r1_n  = n1;
                if (e1 || n1 != 0)
                    co_return;
                auto [e2, n2] =
                    co_await s2.recv(capy::mutable_buffer(buf1, sizeof(buf1)));
                r2_ec = e2;
                r2_n  = n2;

                std::ignore = co_await s1.send(capy::const_buffer(nullptr, 0));
                std::ignore = co_await s1.send(capy::const_buffer("cd", 2));

                auto [e3, n3] = co_await s2.recv(capy::mutable_buffer(nullptr, 0));
                r3_ec         = e3;
                r3_n          = n3;
                auto [e4, n4] =
                    co_await s2.recv(capy::mutable_buffer(buf2, sizeof(buf2)));
                r4_ec = e4;
                r4_n  = n4;
            };

            capy::run_async(ex)(task());
            ioc.run();

            BOOST_TEST(!r1_ec);
            BOOST_TEST_EQ(r1_n, 0u);
            BOOST_TEST(!r2_ec);
            BOOST_TEST_EQ(r2_n, 2u);
            BOOST_TEST(std::memcmp(buf1, "ab", 2) == 0);
            BOOST_TEST(!r3_ec);
            BOOST_TEST_EQ(r3_n, 0u);
            BOOST_TEST(!r4_ec);
            BOOST_TEST_EQ(r4_n, 2u);
            BOOST_TEST(std::memcmp(buf2, "cd", 2) == 0);
        }
    }

    void testAssignOnOpenIsAlreadyOpen()
    {
        io_context ioc(Backend);
        local_datagram_socket obj(ioc);
        BOOST_TEST(!obj.open());
        auto held  = obj.native_handle();
        int second = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        BOOST_TEST(second >= 0);
        BOOST_TEST(obj.assign(second) == error::already_open);
        BOOST_TEST(obj.assign(held) == error::already_open);
        BOOST_TEST_EQ(obj.native_handle(), held);
        BOOST_TEST(::fcntl(second, F_GETFD) >= 0);
        ::close(second);
    }

    void run()
    {
        testAssignOnOpenIsAlreadyOpen();
        testSendToMissingPathReportsError();
        testWaitWriteReady();

        testConstruction();
        testOpen();
        testMove();
        testConnectAutoOpen();
        testMoveAssign();
        testCancelOnClosed();
        testNativeHandleClosed();
        testEndpointsClosed();
        testEndpointsBound();
        testShutdown();
        testBindClosed();
        testReleaseClosedFails();
        testAvailableClosedFails();
        testAvailable();
        testAssignOverOpenKeepsPending();
        testAssignBadFdThrows();
        testAssignRejectedFdStaysOpen();
        testRelease();
        testClosedOpsComplete();
        testOptionErrors();
        testCancelPendingRecv();
        testSendRecvConnected();
        testExplicitBind();
        testSendToRecvFrom();
        testZeroByteDatagram();
        testBindFailure();
        testDatagramBoundary();
        testRecvPeek();
        testRecvFromPeek();
        testDestroyWithQueuedReceive();
#ifdef __linux__
        testAbstractSocket();
#endif
    }
};

COROSIO_BACKEND_TESTS(
    local_datagram_socket_test, "boost.corosio.local_datagram_socket")

} // namespace boost::corosio

#endif // BOOST_COROSIO_POSIX
