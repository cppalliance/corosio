//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Coverage tests for reactor-backend code paths that are not exercised by
// the per-type unit tests. Targets: multi-op queueing on the same fd,
// wait_type::error completions, scatter-gather (multi-buffer) I/O, acceptor
// wait variants, datagram zero-length receive, shutdown variants, and
// close-during-pending-op races.

#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/scheduler.hpp>

#include <boost/corosio/delay.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#if BOOST_COROSIO_POSIX
#include <boost/corosio/local_datagram_socket.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/native/native_local_stream_acceptor.hpp>
#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <boost/corosio/local_connect_pair.hpp>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "wait_helpers.hpp"

namespace boost::corosio {

template<auto Backend>
struct reactor_paths_test
{
    // Spawn a read and a write coroutine on the same socket concurrently.
    // Exercises the descriptor_state branch where a single edge event
    // contains both read and write readiness for the same fd.
    void testConcurrentReadWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        constexpr std::string_view payload = "concurrent";
        char read_buf[64]                  = {};

        std::error_code read_ec;
        std::error_code write_ec;
        std::size_t read_n  = 0;
        std::size_t write_n = 0;

        auto reader = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.read_some(
                capy::mutable_buffer(read_buf, sizeof(read_buf)));
            read_ec = ec;
            read_n  = n;
        };
        auto writer = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.write_some(
                capy::const_buffer(payload.data(), payload.size()));
            write_ec = ec;
            write_n  = n;
        };
        auto peer_writer = [&]() -> capy::task<> {
            // Brief delay so the read side parks first.
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            [[maybe_unused]] auto [ec, n] = co_await s2.write_some(
                capy::const_buffer(payload.data(), payload.size()));
        };

        capy::run_async(ex)(reader());
        capy::run_async(ex)(writer());
        capy::run_async(ex)(peer_writer());
        ioc.run();

        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(read_n, payload.size());
        BOOST_TEST(!write_ec);
        BOOST_TEST_EQ(write_n, payload.size());
    }

    // Park a wait_type::error op while a connect to an unreachable port
    // is in progress. The EPOLLERR/SO_ERROR delivery triggers the
    // wait_error_op completion path in descriptor_state's err block.
    // Bounded by a fallback cancel so the wait doesn't hang if the
    // backend does not surface the error as wait_type::error completion.
    void testConnectErrorFiresWaitError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        std::error_code conn_ec;
        bool conn_done = false;
        std::error_code wait_ec;
        bool wait_done = false;

        auto connector = [&]() -> capy::task<> {
            auto [ec] =
                co_await sock.connect(endpoint(ipv4_address::loopback(), 1));
            conn_ec   = ec;
            conn_done = true;
        };
        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await sock.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(500));
            sock.cancel();
        };

        capy::run_async(ex)(connector());
        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(conn_done);
        BOOST_TEST(conn_ec);
        BOOST_TEST(wait_done);
    }

    // Connect to an unreachable peer; the failed handshake delivers
    // EPOLLERR. Exercises descriptor_state's error branch.
    void testConnectFailureReportsError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        // Use port 1 which is well-known reserved and very unlikely to
        // be listening; the resulting connect will get RST or fail.
        std::error_code conn_ec;
        bool conn_done = false;
        auto task      = [&]() -> capy::task<> {
            auto [ec] =
                co_await sock.connect(endpoint(ipv4_address::loopback(), 1));
            conn_ec   = ec;
            conn_done = true;
        };

        capy::run_async(ex)(task());
        ioc.run();

        BOOST_TEST(conn_done);
        BOOST_TEST(conn_ec);
    }

    // wait_type::error should complete when peer closes (reactor delivers
    // HUP via the err/ready_events path). Bounded by a cancel delay because
    // not every backend reports HUP as an error condition.
    void testWaitForError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto closer = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            s2.close();
            // Bound the wait: cancel s1 after another delay if the peer
            // close did not surface as an error condition.
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(200));
            s1.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(closer());
        ioc.run();

        BOOST_TEST(wait_done);
        // wait_ec may be: success (HUP), specific errno, or canceled —
        // all valid termination conditions for a parked wait_error op.
    }

    // Cancel a parked wait_type::error op via socket.cancel(). Exercises the
    // wait_error_op cancellation path through reactor_basic_socket::do_cancel.
    void testCancelWaitForError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            s1.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // Multi-buffer (scatter-gather) read. Exercises the readv() branch in
    // reactor_stream_socket::do_read_some.
    void testScatterRead()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        constexpr std::string_view payload = "scatter-gather-payload-data";
        char buf1[8]                       = {};
        char buf2[8]                       = {};
        char buf3[32]                      = {};

        std::error_code read_ec;
        std::size_t read_n = 0;

        auto reader = [&]() -> capy::task<> {
            std::array<capy::mutable_buffer, 3> bufs = {
                capy::mutable_buffer(buf1, sizeof(buf1)),
                capy::mutable_buffer(buf2, sizeof(buf2)),
                capy::mutable_buffer(buf3, sizeof(buf3)),
            };
            auto [ec, n] = co_await s1.read_some(bufs);
            read_ec      = ec;
            read_n       = n;
        };
        auto writer = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            [[maybe_unused]] auto [ec, n] = co_await s2.write_some(
                capy::const_buffer(payload.data(), payload.size()));
        };

        capy::run_async(ex)(reader());
        capy::run_async(ex)(writer());
        ioc.run();

        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(read_n, payload.size());
    }

    // Write a large payload into a socket with a tiny send buffer to
    // force the EAGAIN path inside do_write_some, which parks the op in
    // desc_state.write_op and re-arms via EPOLLOUT.
    void testWriteEAGAIN()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        // Shrink kernel buffers as much as possible.
        test::must_ok(s1.set_option(socket_option::send_buffer_size(1024)));
        test::must_ok(s2.set_option(socket_option::receive_buffer_size(1024)));

        constexpr std::size_t total = std::size_t{256} * 1024; // 256 KiB
        std::vector<char> payload(total, 'X');

        std::error_code write_ec;
        std::size_t bytes_written = 0;
        std::error_code read_ec;
        std::size_t bytes_read = 0;

        auto writer = [&]() -> capy::task<> {
            std::size_t off = 0;
            while (off < payload.size())
            {
                auto [ec, n] = co_await s1.write_some(
                    capy::const_buffer(
                        payload.data() + off, payload.size() - off));
                if (ec)
                {
                    write_ec = ec;
                    co_return;
                }
                off += n;
                bytes_written = off;
            }
        };
        auto reader = [&]() -> capy::task<> {
            std::vector<char> buf(4096);
            while (bytes_read < total)
            {
                auto [ec, n] = co_await s2.read_some(
                    capy::mutable_buffer(buf.data(), buf.size()));
                if (ec)
                {
                    read_ec = ec;
                    co_return;
                }
                if (n == 0)
                    co_return;
                bytes_read += n;
            }
        };

        capy::run_async(ex)(writer());
        capy::run_async(ex)(reader());
        ioc.run();

        BOOST_TEST(!write_ec);
        BOOST_TEST_EQ(bytes_written, total);
        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(bytes_read, total);
    }

    // Multi-buffer (gather) write. Exercises the writev() branch in
    // reactor_stream_socket::do_write_some.
    void testGatherWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        constexpr std::string_view part1 = "hello-";
        constexpr std::string_view part2 = "scatter-";
        constexpr std::string_view part3 = "world";

        std::error_code write_ec;
        std::size_t write_n    = 0;
        char read_buf[64]      = {};
        std::size_t total_read = 0;
        std::error_code read_ec;

        auto writer = [&]() -> capy::task<> {
            std::array<capy::const_buffer, 3> bufs = {
                capy::const_buffer(part1.data(), part1.size()),
                capy::const_buffer(part2.data(), part2.size()),
                capy::const_buffer(part3.data(), part3.size()),
            };
            auto [ec, n] = co_await s1.write_some(bufs);
            write_ec     = ec;
            write_n      = n;
        };
        auto reader = [&]() -> capy::task<> {
            // Drain until we have the full expected payload or no more data.
            std::size_t expected = part1.size() + part2.size() + part3.size();
            while (total_read < expected)
            {
                auto [ec, n] = co_await s2.read_some(
                    capy::mutable_buffer(
                        read_buf + total_read, sizeof(read_buf) - total_read));
                if (ec)
                {
                    read_ec = ec;
                    co_return;
                }
                if (n == 0)
                    co_return;
                total_read += n;
            }
        };

        capy::run_async(ex)(writer());
        capy::run_async(ex)(reader());
        ioc.run();

        BOOST_TEST(!write_ec);
        BOOST_TEST_EQ(write_n, part1.size() + part2.size() + part3.size());
        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(total_read, part1.size() + part2.size() + part3.size());
    }

    // Acceptor wait_type::write fails uniformly: writability carries
    // no meaning for a listener. Exercises the early return path in
    // reactor_acceptor::do_wait.
    void testAcceptorWaitWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto bec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);
        auto lec = acc.listen();
        BOOST_TEST(!lec);

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.wait(wait_type::write);
            wait_ec   = ec;
            wait_done = true;
        };

        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == std::errc::operation_not_supported);
    }

    // Cancel a parked acceptor wait_type::error. Exercises the
    // wait_er_ cancel path in reactor_acceptor::do_cancel.
    void testAcceptorWaitErrorCancelled()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        auto bec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);
        auto lec = acc.listen();
        BOOST_TEST(!lec);

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            acc.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // An unbackpressured UDP socket probes writable, so wait_type::write
    // completes without parking.
    void testUdpWaitWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v4));
        auto bec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await sock.wait(wait_type::write);
            wait_ec   = ec;
            wait_done = true;
        };

        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);
    }

    // UDP wait_type::error then cancel. Exercises wait_er_ cancel path
    // on reactor_datagram_socket.
    void testUdpWaitErrorCancel()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v4));
        auto bec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await sock.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            sock.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // UDP recv_from with a zero-length buffer should wait for and dequeue
    // a zero-length datagram and capture the source endpoint.
    void testUdpRecvFromEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket sock(ioc);
        udp_socket sender(ioc);
        BOOST_TEST(!sock.open(family::v4));
        BOOST_TEST(!sender.open(family::v4));
        auto bec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);
        auto sbec = sender.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!sbec);

        std::error_code rf_ec;
        std::size_t rf_n = 1;
        endpoint src;

        auto reader = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await sock.recv_from(capy::mutable_buffer(nullptr, 0), src);
            rf_ec = ec;
            rf_n  = n;
        };

        auto writer = [&]() -> capy::task<> {
            std::ignore = co_await sender.send_to(
                capy::const_buffer(nullptr, 0), sock.local_endpoint());
        };

        capy::run_async(ex)(reader());
        capy::run_async(ex)(writer());
        ioc.run();

        BOOST_TEST(!rf_ec);
        BOOST_TEST_EQ(rf_n, 0u);
        BOOST_TEST_EQ(src, sender.local_endpoint());
    }

    // UDP send with a zero-length buffer should complete immediately.
    void testUdpSendEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Use a connected pair to avoid sendto address issues.
        udp_socket s1(ioc);
        udp_socket s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        auto e1 = s1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e1);
        auto e2 = s2.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e2);
        auto port = s2.local_endpoint().port();

        std::error_code conn_ec;
        bool conn_done    = false;
        auto connect_task = [&]() -> capy::task<> {
            auto [ec] =
                co_await s1.connect(endpoint(ipv4_address::loopback(), port));
            conn_ec   = ec;
            conn_done = true;
        };
        capy::run_async(ex)(connect_task());
        ioc.run();
        ioc.restart();
        BOOST_TEST(conn_done);
        BOOST_TEST(!conn_ec);

        std::error_code send_ec;
        std::size_t send_n = 1;

        auto sender = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.send(capy::const_buffer(nullptr, 0));
            send_ec      = ec;
            send_n       = n;
        };

        capy::run_async(ex)(sender());
        ioc.run();

        // Zero-length UDP send: Linux accepts; macOS returns EMSGSIZE;
        // various Windows variants return EINVAL or other errnos. The
        // library send path is exercised regardless.
        if (!send_ec)
            BOOST_TEST_EQ(send_n, 0u);
    }

    // Connected UDP recv with zero-length buffer (do_recv empty path).
    void testUdpRecvEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket s1(ioc);
        udp_socket s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        auto e1 = s1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e1);
        auto e2 = s2.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e2);
        auto port = s2.local_endpoint().port();

        std::error_code conn_ec;
        bool conn_done    = false;
        auto connect_task = [&]() -> capy::task<> {
            auto [ec] =
                co_await s1.connect(endpoint(ipv4_address::loopback(), port));
            conn_ec   = ec;
            conn_done = true;
        };
        capy::run_async(ex)(connect_task());
        ioc.run();
        ioc.restart();
        BOOST_TEST(conn_done);
        BOOST_TEST(!conn_ec);

        std::error_code recv_ec;
        std::size_t recv_n = 1;

        auto receiver = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.recv(capy::mutable_buffer(nullptr, 0));
            recv_ec      = ec;
            recv_n       = n;
        };

        auto writer = [&]() -> capy::task<> {
            std::ignore = co_await s2.send_to(
                capy::const_buffer(nullptr, 0), s1.local_endpoint());
        };

        capy::run_async(ex)(receiver());
        capy::run_async(ex)(writer());
        ioc.run();

        BOOST_TEST(!recv_ec);
        BOOST_TEST_EQ(recv_n, 0u);
    }

    // Connected UDP send_to with proper endpoint should still parse correctly.
    void testUdpSendToEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket s1(ioc);
        udp_socket s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        auto e1 = s1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e1);
        auto e2 = s2.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e2);
        auto port = s2.local_endpoint().port();

        std::error_code send_ec;
        std::size_t send_n = 1;

        auto sender = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.send_to(
                capy::const_buffer(nullptr, 0),
                endpoint(ipv4_address::loopback(), port));
            send_ec = ec;
            send_n  = n;
        };

        capy::run_async(ex)(sender());
        ioc.run();

        // Zero-length UDP send_to: same platform variation as testUdpSendEmpty.
        // The library send_to path is exercised regardless of the
        // platform's specific errno.
        if (!send_ec)
            BOOST_TEST_EQ(send_n, 0u);
    }

    // Shutdown both directions on a stream socket.
    void testShutdownBoth()
    {
        io_context ioc(Backend);
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        bool ok   = false;
        auto task = [&]() -> capy::task<> {
            BOOST_TEST(!s1.shutdown(shutdown_both));
            ok = true;
            co_return;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(ok);
    }

    // Shutdown receive direction.
    void testShutdownReceive()
    {
        io_context ioc(Backend);
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        bool ok   = false;
        auto task = [&]() -> capy::task<> {
            BOOST_TEST(!s1.shutdown(shutdown_receive));
            ok = true;
            co_return;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(ok);
    }

    // Close a UDP socket with a parked wait. Exercises the close path's
    // claim-and-repost over wait_er_/wait_rd_/wait_wr_ slots.
    void testUdpCloseWhileWaiting()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v4));
        auto bec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await sock.wait(wait_type::read);
            wait_ec   = ec;
            wait_done = true;
        };
        auto closer = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            sock.close();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(closer());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // Multiple acceptors on the same scheduler accept concurrently.
    // Exercises reactor's multi-fd registration and dispatch path.
    void testMultipleAcceptors()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        constexpr int N = 3;
        std::vector<tcp_acceptor> accs;
        std::vector<tcp_socket> peers;
        std::vector<tcp_socket> clients;
        std::vector<std::uint16_t> ports;
        accs.reserve(N);
        peers.reserve(N);
        clients.reserve(N);
        ports.reserve(N);

        for (int i = 0; i < N; ++i)
        {
            accs.emplace_back(ioc);
            BOOST_TEST(!accs.back().open());
            test::must_ok(
                accs.back().set_option(socket_option::reuse_address(true)));
            BOOST_TEST(
                !accs.back().bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!accs.back().listen());
            ports.push_back(accs.back().local_endpoint().port());
            peers.emplace_back(ioc);
            clients.emplace_back(ioc);
            BOOST_TEST(!clients.back().open());
        }

        std::array<bool, N> accept_done{};
        std::array<bool, N> connect_done{};

        for (int i = 0; i < N; ++i)
        {
            capy::run_async(ex)(
                [](tcp_acceptor& a, tcp_socket& p, bool& done) -> capy::task<> {
                    [[maybe_unused]] auto [ec] = co_await a.accept(p);
                    done                       = true;
                }(accs[i], peers[i], accept_done[i]));
            capy::run_async(ex)(
                [](tcp_socket& c, endpoint ep, bool& done) -> capy::task<> {
                    [[maybe_unused]] auto [ec] = co_await c.connect(ep);
                    done                       = true;
                }(clients[i], endpoint(ipv4_address::loopback(), ports[i]),
                                                           connect_done[i]));
        }

        ioc.run();

        for (int i = 0; i < N; ++i)
        {
            BOOST_TEST(accept_done[i]);
            BOOST_TEST(connect_done[i]);
        }
    }

    // Stop-token cancel of a parked wait(read). Exercises cancel_single_op
    // via the per-op canceller (not socket.cancel()), which dispatches
    // through op_to_desc_slot for the wait_rd_ slot.
    void testStopTokenWaitRead()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        std::stop_source ss;
        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::read);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // Stop-token cancel of wait(error).
    void testStopTokenWaitError()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        auto [s1, s2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        std::stop_source ss;
        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // Stop-token cancel of a UDP recv. Exercises cancel_single_op on the
    // recv_rd_ slot in reactor_datagram_socket.
    void testStopTokenUdpRecv()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket s1(ioc);
        udp_socket s2(ioc);
        BOOST_TEST(!s1.open(family::v4));
        BOOST_TEST(!s2.open(family::v4));
        auto e1 = s1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e1);
        auto e2 = s2.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!e2);
        auto port = s2.local_endpoint().port();

        std::error_code conn_ec;
        bool conn_done    = false;
        auto connect_task = [&]() -> capy::task<> {
            auto [ec] =
                co_await s1.connect(endpoint(ipv4_address::loopback(), port));
            conn_ec   = ec;
            conn_done = true;
        };
        capy::run_async(ex)(connect_task());
        ioc.run();
        ioc.restart();
        BOOST_TEST(conn_done);
        BOOST_TEST(!conn_ec);

        std::stop_source ss;
        std::error_code recv_ec;
        bool recv_done = false;
        char buf[64];

        auto receiver = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, n] =
                co_await s1.recv(capy::mutable_buffer(buf, sizeof(buf)));
            recv_ec   = ec;
            recv_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(receiver());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(recv_ec == capy::cond::canceled);
    }

    // Stop-token cancel of a UDP recv_from.
    void testStopTokenUdpRecvFrom()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket sock(ioc);
        BOOST_TEST(!sock.open(family::v4));
        auto bec = sock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        std::stop_source ss;
        std::error_code recv_ec;
        bool recv_done = false;
        endpoint src;
        char buf[64];

        auto receiver = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, n] = co_await sock.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), src);
            recv_ec   = ec;
            recv_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(receiver());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(recv_done);
        BOOST_TEST(recv_ec == capy::cond::canceled);
    }

    // Stop-token cancel of an acceptor accept().
    void testStopTokenAcceptorAccept()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        std::stop_source ss;
        std::error_code accept_ec;
        bool accept_done = false;
        tcp_socket peer(ioc);

        auto acceptor_task = [&]() -> capy::task<> {
            auto [ec]   = co_await acc.accept(peer);
            accept_ec   = ec;
            accept_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(acceptor_task());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(accept_done);
        BOOST_TEST(accept_ec == capy::cond::canceled);
    }

    // configure_reactor with budget_init > budget_max clamps.
    void testIoContextOptionsBudgetInitClamp()
    {
        io_context_options opts;
        opts.inline_budget_initial = 100;
        opts.inline_budget_max     = 5;
        opts.unassisted_budget     = 200;
        io_context ioc(Backend, opts);
        // Construction succeeds; values are silently clamped.
        BOOST_TEST(true);
    }

    // Issue wait() with an already-stopped token. Exercises the
    // op.cancelled.load() == true branch in reactor_acceptor::do_wait.
    void testWaitWithPreCancelledToken()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        std::stop_source ss;
        ss.request_stop(); // Already stopped before the wait registers.
        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await acc.wait(wait_type::read);
            wait_ec   = ec;
            wait_done = true;
        };

        capy::run_async(ex, ss.get_token())(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

#if BOOST_COROSIO_POSIX
    // A connect held in SYN_SENT (backlog-full loopback listener drops
    // the SYN) must stay pending: SO_ERROR reads 0 while the handshake
    // is in flight, and a completion decided from that alone reports a
    // false success. The fresh socket's spurious writable event
    // (raised at registration, delivered after the connect parks)
    // drives the stale entry into the connect completion check.
    void testConnectPendingNotFalselyCompleted()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Raw listener with a full accept queue: listen(fd, 0) admits
        // one connection; the filler occupies it, so further SYNs are
        // dropped and the victim connect stays in SYN_SENT.
        int lst = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(lst >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        // htonl/ntohs are macros on the BSDs; they must stay unqualified.
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0;
        BOOST_TEST(
            ::bind(lst, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        BOOST_TEST(::listen(lst, 0) == 0);
        socklen_t alen = sizeof(addr);
        BOOST_TEST(
            ::getsockname(lst, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);

        // Occupy the queue. Platform variation is tolerated: if the
        // filler is refused, the victim will be refused too, which the
        // assertions below accept — only a false success is a failure.
        int filler = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(filler >= 0);
        std::ignore =
            ::connect(filler, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));

        auto port = ntohs(addr.sin_port);

        tcp_socket sock(ioc);
        BOOST_TEST(!sock.open());

        auto [t1, t2] = test::must(test::make_socket_pair(ioc));

        std::error_code conn_ec;
        bool conn_done   = false;
        bool cancel_sent = false;

        // The parked read sequences the cancel strictly after the
        // driver's connect has initiated: t1 only becomes readable
        // from the driver's own "go" write, and the canceller's wake
        // is processed only after the driver has parked.
        auto canceller = [&]() -> capy::task<> {
            char c[2];
            [[maybe_unused]] auto [ec, n] =
                co_await t1.read_some(capy::mutable_buffer(c, sizeof(c)));
            // Drain the ready queue before cancelling: a falsely
            // completed connect is already posted at this point, and
            // cancelling first would mark the op cancelled and mask
            // the wrong ec at delivery. Let it deliver, then cancel
            // the (correctly) parked op.
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(1));
            cancel_sent = true;
            sock.cancel();
        };
        auto driver = [&]() -> capy::task<> {
            // Yield through one reactor cycle with no op parked so the
            // fresh socket's spurious writable event is dispatched and
            // latched before the connect begins.
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(1));
            [[maybe_unused]] auto [sec, sn] =
                co_await t2.write_some(capy::const_buffer("go", 2));
            auto [ec] =
                co_await sock.connect(endpoint(ipv4_address::loopback(), port));
            conn_ec   = ec;
            conn_done = true;
        };

        capy::run_async(ex)(canceller());
        capy::run_async(ex)(driver());
        ioc.run();

        // Outcomes vary by how the platform treats the full queue:
        // canceled where the SYN is silently held (Linux), a genuine
        // connect error where it refuses, or a genuine success where
        // the handshake machinery answers regardless (BSDs) — there
        // the held-in-flight scenario is unconstructible. The bug
        // under test is uniquely a success with no established peer.
        bool false_success = false;
        if (!conn_ec)
        {
#if defined(TCP_INFO)
            // The bug under test is uniquely a success reported while
            // the handshake is still in flight, so ask the kernel for
            // the transport state directly. Post-hoc witnesses are
            // unreliable here: a connection the overflowing listener
            // established and then reset loses its peer, and the
            // reactor's own error dispatch may have consumed the
            // recorded reset from SO_ERROR already.
            tcp_info ti{};
            socklen_t tlen = sizeof(ti);
            if (::getsockopt(
                    sock.native_handle(), IPPROTO_TCP, TCP_INFO, &ti, &tlen) ==
                0)
            {
                // TCP_SYN_SENT / TCPS_SYN_SENT on every target; the
                // enum and macro spellings differ, the value does not.
                false_success = ti.tcpi_state == 2;
            }
#else
            // No transport-state query on this platform: a success
            // with no peer and nothing recorded is the bug's shape,
            // while an established-then-reset connection records the
            // reset.
            sockaddr_storage peer{};
            socklen_t plen = sizeof(peer);
            if (::getpeername(
                    sock.native_handle(), reinterpret_cast<sockaddr*>(&peer),
                    &plen) != 0)
            {
                int soerr       = 0;
                socklen_t sslen = sizeof(soerr);
                std::ignore     = ::getsockopt(
                    sock.native_handle(), SOL_SOCKET, SO_ERROR, &soerr, &sslen);
                false_success = soerr == 0;
            }
#endif
        }
        BOOST_TEST(cancel_sent);
        BOOST_TEST(conn_done);
        BOOST_TEST(!false_success);

        ::close(filler);
        ::close(lst);
    }

    // A wait_type::error initiated after the error condition already
    // exists must complete via the initiation probe: the parked read
    // that reported the reset consumed the readiness edge, so no
    // further event will arrive to complete a parked wait.
    void testWaitErrorPreexisting()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        // Default pair sets linger(true, 0) so close() sends RST,
        // leaving a persistent error condition on the peer.
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        std::error_code read_ec;
        std::error_code wait_ec;
        bool wait_done = false;
        bool skipped   = false;

        auto waiter = [&]() -> capy::task<> {
            char c;
            [[maybe_unused]] auto [rec, rn] =
                co_await s1.read_some(capy::mutable_buffer(&c, 1));
            read_ec = rec;
            // Reporting the reset consumed SO_ERROR. Linux keeps
            // POLLHUP visible on the dead socket; on a platform that
            // retains no kernel-visible evidence the wait would park,
            // so skip instead of hanging there.
            pollfd pfd{};
            pfd.fd     = s1.native_handle();
            pfd.events = POLLPRI;
            if (::poll(&pfd, 1, 0) <= 0)
            {
                skipped = true;
                co_return;
            }
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto closer = [&]() -> capy::task<> {
            s2.close();
            co_return;
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(closer());
        ioc.run();

        BOOST_TEST(read_ec);
        BOOST_TEST(skipped || wait_done);
        // wait_ec is unspecified: success from a probe hit, or the
        // socket error if an event delivered it first. Completion
        // itself is the contract under test.
    }

    // Data and a reset that arrive in one event for a parked read must
    // come back in the kernel's order: the data, then the reset.
    void testParkedReadDataBeforeReset()
    {
        io_context ioc(Backend);
        auto ex       = ioc.get_executor();
        auto [s1, s2] = test::must(test::make_socket_pair(ioc));

        constexpr std::string_view payload = "data before reset";
        char buf[64]                       = {};
        std::size_t first_n                = 0;
        std::error_code first_ec;
        std::error_code second_ec;
        bool data_landed  = false;
        bool ack_landed   = false;
        bool reset_landed = false;

        auto reader = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            first_ec = ec;
            first_n  = n;
            auto [ec2, n2] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n2;
            second_ec   = ec2;
        };
        // Polls `s` for up to 10 s until it reports `events`.
        auto await_event = [](tcp_socket& s, short events) {
            pollfd pfd{};
            pfd.fd     = s.native_handle();
            pfd.events = events;
            for (int i = 0; i < 1000; ++i)
                if (::poll(&pfd, 1, 10) > 0 && (pfd.revents & events))
                    return true;
            return false;
        };
        // Runs after the read parks, and holds the io thread until the
        // data and the reset have both landed, so the reactor sees them
        // in one event.
        auto resetter = [&]() -> capy::task<> {
            BOOST_TEST_EQ(
                ::send(s2.native_handle(), payload.data(), payload.size(), 0),
                static_cast<ssize_t>(payload.size()));
            data_landed = await_event(s1, POLLIN);
            // FreeBSD takes a reset only at the sequence it last acked,
            // and it delays the ack of the payload. An early reset gets a
            // challenge ACK, and the closed port's answer to it is rate
            // limited and never resent. A byte back from s1 carries the
            // ack, so the reset from s2 is taken when it arrives.
            if (data_landed)
            {
                char const ack = 'a';
                BOOST_TEST_EQ(::send(s1.native_handle(), &ack, 1, 0), 1);
                ack_landed = await_event(s2, POLLIN);
            }
            if (ack_landed)
            {
                s2.close();
                reset_landed = await_event(s1, POLLHUP);
            }
            // Free the parked read so the run ends; the checks below fail.
            if (!reset_landed)
                s1.close();
            co_return;
        };

        capy::run_async(ex)(reader());
        capy::run_async(ex)(resetter());
        ioc.run();

        BOOST_TEST(data_landed);
        BOOST_TEST(ack_landed);
        BOOST_TEST(reset_landed);
        BOOST_TEST(!first_ec);
        BOOST_TEST_EQ(std::string_view(buf, first_n), payload);
        BOOST_TEST(second_ec == std::errc::connection_reset);
    }

    // A zero-length datagram must satisfy wait_read: readiness
    // reflects a queued datagram, not a byte count, and the probe
    // must not treat an empty payload as not-ready.
    void testWaitReadZeroLengthDatagram()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        udp_socket rsock(ioc);
        BOOST_TEST(!rsock.open(family::v4));
        auto bec = rsock.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        udp_socket ssock(ioc);
        BOOST_TEST(!ssock.open(family::v4));

        std::error_code wait_ec;
        bool wait_done = false;
        bool skipped   = false;
        std::error_code recv_ec;
        std::size_t recv_n = 42;

        auto task = [&]() -> capy::task<> {
            [[maybe_unused]] auto [sec, sn] = co_await ssock.send_to(
                capy::const_buffer(nullptr, 0), rsock.local_endpoint());
            // Some platforms reject zero-length datagram sends (same
            // variation as testUdpSendToEmpty); nothing is queued
            // then, so there is no readiness to wait for.
            if (sec)
            {
                skipped = true;
                co_return;
            }
            auto [wec] = co_await rsock.wait(wait_type::read);
            wait_ec    = wec;
            wait_done  = true;
            char buf[4];
            endpoint source;
            auto [rec, rn] = co_await rsock.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
            recv_ec = rec;
            recv_n  = rn;
        };

        capy::run_async(ex)(task());
        ioc.run();

        if (!skipped)
        {
            BOOST_TEST(wait_done);
            BOOST_TEST(!wait_ec);
            BOOST_TEST(!recv_ec);
            BOOST_TEST_EQ(recv_n, 0u);
        }
    }

    // io_context rejects max_events == 0 before the reactor sees it.
    // IOCP ignores max_events_per_poll (no batch poll), so this is
    // meaningful only on the reactor backends.
    void testIoContextOptionsMaxEventsZero()
    {
        io_context_options opts;
        opts.max_events_per_poll = 0;
        bool threw               = false;
        try
        {
            [[maybe_unused]] io_context ioc(Backend, opts);
        }
        catch (std::invalid_argument const&)
        {
            threw = true;
        }
        BOOST_TEST(threw);
    }

    // Assign a non-AF_UNIX fd to a local_stream_socket: validation
    // returns EAFNOSUPPORT (do_assign_fd::ss_family != AF_UNIX path).
    void testLocalStreamAssignWrongFamily()
    {
        io_context ioc(Backend);

        // Create a TCP socket fd that's not AF_UNIX.
        int tcp_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        BOOST_TEST(tcp_fd >= 0);

        local_stream_socket sock(ioc);
        BOOST_TEST(
            sock.assign(tcp_fd) == std::errc::address_family_not_supported);
        // rejection leaves ownership with the caller
        if (!sock.is_open())
            ::close(tcp_fd);
    }

    // Assign a stream-type fd (AF_UNIX SOCK_STREAM) to local_datagram_socket:
    // validation returns EPROTOTYPE.
    void testLocalDgramAssignWrongType()
    {
        io_context ioc(Backend);

        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        BOOST_TEST(fd >= 0);

        local_datagram_socket sock(ioc);
        BOOST_TEST(sock.assign(fd) == std::errc::wrong_protocol_type);
        if (!sock.is_open())
            ::close(fd);
    }
    // Local stream socket wait_type::error then cancel. Exercises the
    // local-endpoint specialization of reactor_stream_socket.
    void testLocalStreamWaitErrorCancel()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            s1.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // A connected local stream probes writable, so wait_type::write
    // completes without parking.
    void testLocalStreamWaitWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::write);
            wait_ec   = ec;
            wait_done = true;
        };

        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);
    }

    // Local stream scatter-gather read.
    void testLocalStreamScatterRead()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        constexpr std::string_view payload = "local-scatter-read-payload";
        char a[6]                          = {};
        char b[6]                          = {};
        char c[64]                         = {};

        std::error_code read_ec;
        std::size_t read_n = 0;

        auto reader = [&]() -> capy::task<> {
            std::array<capy::mutable_buffer, 3> bufs = {
                capy::mutable_buffer(a, sizeof(a)),
                capy::mutable_buffer(b, sizeof(b)),
                capy::mutable_buffer(c, sizeof(c)),
            };
            auto [ec, n] = co_await s1.read_some(bufs);
            read_ec      = ec;
            read_n       = n;
        };
        auto writer = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(10));
            [[maybe_unused]] auto [ec, n] = co_await s2.write_some(
                capy::const_buffer(payload.data(), payload.size()));
        };

        capy::run_async(ex)(reader());
        capy::run_async(ex)(writer());
        ioc.run();

        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(read_n, payload.size());
    }

    // Local stream gather write.
    void testLocalStreamGatherWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        constexpr std::string_view part1 = "aaa-";
        constexpr std::string_view part2 = "bbb-";
        constexpr std::string_view part3 = "ccc";

        std::error_code write_ec;
        std::size_t write_n = 0;

        auto writer = [&]() -> capy::task<> {
            std::array<capy::const_buffer, 3> bufs = {
                capy::const_buffer(part1.data(), part1.size()),
                capy::const_buffer(part2.data(), part2.size()),
                capy::const_buffer(part3.data(), part3.size()),
            };
            auto [ec, n] = co_await s1.write_some(bufs);
            write_ec     = ec;
            write_n      = n;
        };
        auto reader = [&]() -> capy::task<> {
            char buf[64];
            [[maybe_unused]] auto [ec, n] =
                co_await s2.read_some(capy::mutable_buffer(buf, sizeof(buf)));
        };

        capy::run_async(ex)(writer());
        capy::run_async(ex)(reader());
        ioc.run();

        BOOST_TEST(!write_ec);
        BOOST_TEST_EQ(write_n, part1.size() + part2.size() + part3.size());
    }

    // Local datagram socket wait_type::error then cancel.
    void testLocalDgramWaitErrorCancel()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::error);
            wait_ec   = ec;
            wait_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            s1.cancel();
        };

        capy::run_async(ex)(waiter());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(wait_ec == capy::cond::canceled);
    }

    // An unbackpressured local datagram socket probes writable, so
    // wait_type::write completes without parking.
    void testLocalDgramWaitWrite()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code wait_ec;
        bool wait_done = false;

        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::write);
            wait_ec   = ec;
            wait_done = true;
        };

        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(wait_done);
        BOOST_TEST(!wait_ec);
    }

    // Local datagram recv with zero-length buffer.
    void testLocalDgramRecvEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code recv_ec;
        std::size_t recv_n = 1;

        auto receiver = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.recv(capy::mutable_buffer(nullptr, 0));
            recv_ec      = ec;
            recv_n       = n;
        };

        auto writer = [&]() -> capy::task<> {
            std::ignore = co_await s2.send(capy::const_buffer(nullptr, 0));
        };

        capy::run_async(ex)(receiver());
        capy::run_async(ex)(writer());
        ioc.run();

        BOOST_TEST(!recv_ec);
        BOOST_TEST_EQ(recv_n, 0u);
    }

    // Local datagram send with zero-length buffer (connected).
    void testLocalDgramSendEmpty()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code send_ec;
        std::size_t send_n = 1;

        auto sender = [&]() -> capy::task<> {
            auto [ec, n] = co_await s1.send(capy::const_buffer(nullptr, 0));
            send_ec      = ec;
            send_n       = n;
        };

        capy::run_async(ex)(sender());
        ioc.run();

        // Zero-length local datagram send: Linux accepts; macOS returns
        // EMSGSIZE; other platforms vary. The library send path is
        // exercised regardless.
        if (!send_ec)
            BOOST_TEST_EQ(send_n, 0u);
    }

    // Local datagram socket shutdown_both.
    void testLocalDgramShutdownBoth()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code ec;
        auto task = [&]() -> capy::task<> {
            ec = s1.shutdown(shutdown_both);
            co_return;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(!ec);
    }

    // Local datagram socket shutdown_receive.
    void testLocalDgramShutdownReceive()
    {
        io_context ioc(Backend);
        local_datagram_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::error_code ec;
        auto task = [&]() -> capy::task<> {
            ec = s1.shutdown(shutdown_receive);
            co_return;
        };
        capy::run_async(ioc.get_executor())(task());
        ioc.run();
        BOOST_TEST(!ec);
    }

    // Stop-token cancel of a parked local-stream read. Routes through
    // the local stream reactor_op::on_cancel -> cancel_single_op.
    void testStopTokenLocalStreamRead()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        std::stop_source ss;
        std::error_code read_ec;
        bool read_done = false;
        char buf[16];

        auto reader = [&]() -> capy::task<> {
            [[maybe_unused]] auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            read_ec   = ec;
            read_done = true;
        };
        auto canceller = [&]() -> capy::task<> {
            std::ignore =
                co_await corosio::delay(std::chrono::milliseconds(20));
            ss.request_stop();
        };

        capy::run_async(ex, ss.get_token())(reader());
        capy::run_async(ex)(canceller());
        ioc.run();

        BOOST_TEST(read_done);
        BOOST_TEST(read_ec == capy::cond::canceled);
    }

    // Local-stream variant of testWriteEAGAIN; covers the local
    // reactor_write_op::perform_io deferred completion.
    void testLocalStreamWriteEAGAIN()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");

        test::must_ok(s1.set_option(socket_option::send_buffer_size(1024)));
        test::must_ok(s2.set_option(socket_option::receive_buffer_size(1024)));

        constexpr std::size_t total = std::size_t{256} * 1024; // 256 KiB
        std::vector<char> payload(total, 'L');

        std::error_code write_ec;
        std::size_t bytes_written = 0;
        std::error_code read_ec;
        std::size_t bytes_read = 0;

        auto writer = [&]() -> capy::task<> {
            std::size_t off = 0;
            while (off < payload.size())
            {
                auto [ec, n] = co_await s1.write_some(
                    capy::const_buffer(
                        payload.data() + off, payload.size() - off));
                if (ec)
                {
                    write_ec = ec;
                    co_return;
                }
                off += n;
                bytes_written = off;
            }
        };
        auto reader = [&]() -> capy::task<> {
            std::vector<char> buf(4096);
            while (bytes_read < total)
            {
                auto [ec, n] = co_await s2.read_some(
                    capy::mutable_buffer(buf.data(), buf.size()));
                if (ec)
                {
                    read_ec = ec;
                    co_return;
                }
                if (n == 0)
                    co_return;
                bytes_read += n;
            }
        };

        capy::run_async(ex)(writer());
        capy::run_async(ex)(reader());
        ioc.run();

        BOOST_TEST(!write_ec);
        BOOST_TEST_EQ(bytes_written, total);
        BOOST_TEST(!read_ec);
        BOOST_TEST_EQ(bytes_read, total);
    }

    // Park a read on every reactor socket type, then destroy the
    // io_context without completing them. Socket close cancels the
    // parked op and the scheduler drain destroys it without resuming
    // its coroutine (reactor_op::destroy).
    void testShutdownWithParkedOps()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        auto [t1, t2] = test::must(
            test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));

        udp_socket u1(ioc);
        BOOST_TEST(!u1.open(family::v4));
        auto bec = u1.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!bec);

        local_stream_socket ls1(ioc), ls2(ioc);
        if (auto ec = connect_pair(ls1, ls2))
            throw std::system_error(ec, "connect_pair");

        local_datagram_socket ld1(ioc), ld2(ioc);
        if (auto ec = connect_pair(ld1, ld2))
            throw std::system_error(ec, "connect_pair");

        char buf[16];
        endpoint source;

        auto tcp_reader = [&]() -> capy::task<> {
            std::ignore =
                co_await t1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
        };
        auto udp_reader = [&]() -> capy::task<> {
            std::ignore = co_await u1.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), source);
        };
        auto ls_reader = [&]() -> capy::task<> {
            std::ignore =
                co_await ls1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
        };
        auto ld_reader = [&]() -> capy::task<> {
            std::ignore =
                co_await ld1.recv(capy::mutable_buffer(buf, sizeof(buf)));
        };

        capy::run_async(ex)(tcp_reader());
        capy::run_async(ex)(udp_reader());
        capy::run_async(ex)(ls_reader());
        capy::run_async(ex)(ld_reader());

        // Run each coroutine to its parked suspension point only.
        for (int i = 0; i < 4; ++i)
            std::ignore = ioc.run_one();

        // Sockets and io_context destruct here with the ops parked.
        BOOST_TEST_PASS();
    }

    void testNativeLocalAcceptorWaitClosedAndMovedFrom()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        native_local_stream_acceptor<Backend> acc(ioc);
        native_local_stream_acceptor<Backend> moved_from(ioc);
        native_local_stream_acceptor<Backend> moved_to(std::move(moved_from));
        std::ignore = moved_to;

        std::error_code closed_rd_ec;
        std::error_code closed_wr_ec;
        std::error_code moved_rd_ec;
        std::error_code moved_wr_ec;
        bool done = false;

        auto waiter = [&]() -> capy::task<> {
            std::tie(closed_rd_ec) = co_await acc.wait(wait_type::read);
            std::tie(closed_wr_ec) = co_await acc.wait(wait_type::write);
            std::tie(moved_rd_ec)  = co_await moved_from.wait(wait_type::read);
            std::tie(moved_wr_ec)  = co_await moved_from.wait(wait_type::write);
            done                   = true;
        };
        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(closed_rd_ec == std::errc::bad_file_descriptor);
        BOOST_TEST(closed_wr_ec == std::errc::bad_file_descriptor);
        BOOST_TEST(moved_rd_ec == std::errc::bad_file_descriptor);
        BOOST_TEST(moved_wr_ec == std::errc::bad_file_descriptor);
    }

    void testLargeTimeoutClamping()
    {
        // A 64-bit timeout_us that wraps to 0 when truncated to int
        // must clamp to INT_MAX rather than turning into a 0ms poll.
        if constexpr (sizeof(long) >= 8)
        {
            io_context ioc(Backend);
            auto ex     = ioc.get_executor();
            auto& sched = detail::get_scheduler(ioc);

            bool fired = false;
            auto t     = [&]() -> capy::task<> {
                std::ignore = co_await corosio::delay(
                    std::chrono::milliseconds(20));
                fired = true;
            };
            capy::run_async(ex)(t());
            // Park the timer so wait_one() enters the reactor.
            BOOST_TEST_EQ(ioc.poll(), 1u);

            constexpr long wrap_zero_us =
                static_cast<long>(4294967296LL * 1000LL);
            BOOST_TEST_EQ(sched.wait_one(wrap_zero_us), 1u);
            BOOST_TEST(fired);
        }

        // LONG_MAX wait_one and very long timer delay must not overflow
        // or cause select() EINVAL.
        {
            io_context ioc(Backend);
            auto ex     = ioc.get_executor();
            auto& sched = detail::get_scheduler(ioc);

            bool short_fired = false;
            auto long_wait   = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::hours(100000));
            };
            auto short_wait = [&]() -> capy::task<> {
                std::ignore = co_await corosio::delay(
                    std::chrono::milliseconds(20));
                short_fired = true;
            };
            capy::run_async(ex)(long_wait());
            capy::run_async(ex)(short_wait());
            BOOST_TEST_EQ(ioc.poll(), 2u);

            BOOST_TEST_EQ(
                sched.wait_one((std::numeric_limits<long>::max)()), 1u);
            BOOST_TEST(short_fired);
            ioc.stop();
        }
    }

    void testRunOneIgnoresZeroHandlerWakeup()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        int fds[2];
        BOOST_TEST_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        int fl = ::fcntl(fds[0], F_GETFL, 0);
        BOOST_TEST(fl != -1);
        BOOST_TEST_EQ(::fcntl(fds[0], F_SETFL, fl | O_NONBLOCK), 0);

        local_stream_socket s1(ioc);
        BOOST_TEST(!s1.assign(fds[0]));

        char buf[16];
        bool started = false;
        bool done    = false;
        auto reader  = [&]() -> capy::task<> {
            started      = true;
            auto [ec, n] = co_await s1.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = ec;
            std::ignore = n;
            done        = true;
        };
        capy::run_async(ex)(reader());
        // Run the coroutine up to its parked read_some().
        BOOST_TEST_EQ(ioc.run_one(), 1u);
        BOOST_TEST(started);
        BOOST_TEST(!done);

        // Freshly registered fd has an initial EPOLLOUT edge pending,
        // but only a read is parked. poll_one() and run_one_for() must
        // not report 1 when no user handler ran.
        BOOST_TEST_EQ(ioc.poll_one(), 0u);
        BOOST_TEST(!done);
        BOOST_TEST_EQ(ioc.run_one_for(std::chrono::milliseconds(30)), 0u);
        BOOST_TEST(!done);

        // Now send a byte so the parked read completes and run_one()
        // genuinely executes one user handler.
        char const b = 'x';
        BOOST_TEST_EQ(::send(fds[1], &b, 1, MSG_NOSIGNAL), 1);
        BOOST_TEST_EQ(ioc.run_one(), 1u);
        BOOST_TEST(done);

        ::close(fds[1]);
    }

    void testSubMicrosecondTimerAndWaitOneBudget()
    {
        // Sub-microsecond timer must complete cleanly via wait_one().
        {
            io_context ioc(Backend);
            auto ex     = ioc.get_executor();
            auto& sched = detail::get_scheduler(ioc);

            bool fired = false;
            auto t     = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::nanoseconds(500));
                fired = true;
            };
            capy::run_async(ex)(t());
            BOOST_TEST_EQ(ioc.run_one(), 1u);
            if (!fired)
                BOOST_TEST_EQ(sched.wait_one(500'000), 1u);
            BOOST_TEST(fired);
        }

        // A non-blocking reactor pass (more_handlers == true) must not
        // zero wait_one()'s timeout_us before it ever blocks.
        {
            io_context ioc(Backend);
            auto ex     = ioc.get_executor();
            auto& sched = static_cast<detail::reactor_scheduler&>(
                detail::get_scheduler(ioc));

            bool fired = false;
            auto t     = [&]() -> capy::task<> {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(30));
                fired = true;
            };
            capy::run_async(ex)(t());
            BOOST_TEST_EQ(ioc.poll(), 1u);

            struct comp_op final : detail::scheduler_op
            {
                detail::reactor_scheduler* s;
                comp_op* next_to_post = nullptr;
                void operator()() override
                {
                    if (next_to_post)
                        s->post(next_to_post);
                    s->compensating_work_started();
                }
                void destroy() override {}
            };

            comp_op c2;
            c2.s = &sched;
            comp_op c1;
            c1.s            = &sched;
            c1.next_to_post = &c2;

            // Queue is [task_op_, c1]. task_op_ defers once, c1 runs
            // and posts c2 behind task_op_, then task_op_ runs with
            // more_handlers == true (non-blocking), then c2 runs and
            // loops. wait_one() must still have its timeout to wait for
            // the 30ms timer.
            sched.post(&c1);
            BOOST_TEST_EQ(sched.wait_one(500'000), 1u);
            BOOST_TEST(fired);
        }
    }

    void testWaitReadClosedRawFdReturnsEbadf()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        int fds[2];
        BOOST_TEST_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        int fl = ::fcntl(fds[0], F_GETFL, 0);
        BOOST_TEST(fl != -1);
        BOOST_TEST_EQ(::fcntl(fds[0], F_SETFL, fl | O_NONBLOCK), 0);

        local_stream_socket s(ioc);
        BOOST_TEST(!s.assign(fds[0]));

        // Close the raw fd behind the socket's back so poll() reports POLLNVAL.
        BOOST_TEST_EQ(::close(fds[0]), 0);

        std::error_code wait_ec;
        bool done   = false;
        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s.wait(wait_type::read);
            wait_ec   = ec;
            done      = true;
        };
        capy::run_async(ex)(waiter());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(wait_ec == std::errc::bad_file_descriptor);

        ::close(fds[1]);
    }

    void testIpv6AcceptorBindsIpv4Loopback()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        BOOST_TEST(!acc.set_option(socket_option::v6_only(false)));

        auto ec = acc.bind(endpoint(ipv4_address::loopback(), 0));
        BOOST_TEST(!ec);
    }

#if defined(__linux__)
    // Urgent data that a wait for errors already reported must not blind
    // the next wait: once the urgent byte is read, new urgent data
    // completes a wait parked after it.
    void testErrorWaitSeesLaterUrgent()
    {
        io_context ioc(Backend);
        auto [s, peer] = test::must(test::make_socket_pair(ioc));
        int const fd   = static_cast<int>(s.native_handle());
        int const pfd  = static_cast<int>(peer.native_handle());

        auto wait_error = [&](test::wait_result& r) {
            capy::run_async(ioc.get_executor())(
                test::record_wait(s, wait_type::error, r));
        };
        char const urg = '!';

        test::wait_result first;
        wait_error(first);
        test::park(ioc);
        BOOST_TEST_EQ(::send(pfd, &urg, 1, MSG_OOB), 1);
        test::pump_until(ioc, first.done);
        BOOST_TEST(first.done && !first.ec);

        char got = 0;
        BOOST_TEST_EQ(::recv(fd, &got, 1, MSG_OOB), 1);

        test::wait_result second;
        wait_error(second);
        test::park(ioc);
        BOOST_TEST(!second.done);

        BOOST_TEST_EQ(::send(pfd, &urg, 1, MSG_OOB), 1);
        test::pump_until(ioc, second.done);
        if (!second.done)
        {
            s.cancel();
            test::pump_until(ioc, second.done);
        }
        BOOST_TEST(!second.ec);
    }
#endif

#if defined(__linux__)
    // A write parked on a full AF_UNIX socket ends when the peer shuts
    // down both directions without closing: select sees that hangup in
    // the read set only, never in the write set. Linux shuts this side's
    // send direction too; FreeBSD leaves the write blocked on the full
    // buffer, so there is nothing to wake.
    void testParkedWriteSeesPeerHangup()
    {
        io_context ioc(Backend);
        local_stream_socket s1(ioc), s2(ioc);
        if (auto ec = connect_pair(s1, s2))
            throw std::system_error(ec, "connect_pair");
        if (test::fill_send_buffer(s1.native_handle()) == 0)
            return; // the platform refuses to backpressure

        bool done = false;
        std::error_code wec;
        auto writer = [&]() -> capy::task<> {
            char const c = 'x';
            auto [ec, n] = co_await s1.write_some(capy::const_buffer(&c, 1));
            std::ignore  = n;
            wec          = ec;
            done         = true;
        };
        capy::run_async(ioc.get_executor())(writer());
        test::park(ioc);
        BOOST_TEST(!done);

        BOOST_TEST(!s2.shutdown(shutdown_both));
        test::pump_until(ioc, done);
        if (!done)
        {
            s1.cancel();
            test::pump_until(ioc, done);
        }
        BOOST_TEST(
            wec == std::errc::broken_pipe ||
            wec == std::errc::connection_reset);
    }
#endif
#endif

    void testUnopenedSocketOpsBeforeRun()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        tcp_socket ts(ioc);
        udp_socket us(ioc);

        std::error_code connect_ec;
        std::error_code recv_from_ec;
        std::error_code recv_ec;

        char buf[16];
        endpoint src;

        auto t1 = [&]() -> capy::task<> {
            auto [ec] =
                co_await ts.connect(endpoint(ipv4_address::loopback(), 1));
            connect_ec = ec;
        };
        auto t2 = [&]() -> capy::task<> {
            auto [ec, n] = co_await us.recv_from(
                capy::mutable_buffer(buf, sizeof(buf)), src);
            std::ignore  = n;
            recv_from_ec = ec;
        };
        auto t3 = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await us.recv(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            recv_ec     = ec;
        };

        capy::run_async(ex)(t1());
        capy::run_async(ex)(t2());
        capy::run_async(ex)(t3());
        ioc.run();

        BOOST_TEST(connect_ec);
        BOOST_TEST(recv_from_ec == std::errc::bad_file_descriptor);
        BOOST_TEST(recv_ec == std::errc::bad_file_descriptor);
    }

    void run()
    {
        testUnopenedSocketOpsBeforeRun();
        testConcurrentReadWrite();
        testConnectFailureReportsError();
        testConnectErrorFiresWaitError();
        testWaitForError();
        testCancelWaitForError();
        testScatterRead();
        testWriteEAGAIN();
        testGatherWrite();
        testAcceptorWaitWrite();
        testAcceptorWaitErrorCancelled();
        testUdpWaitWrite();
        testUdpWaitErrorCancel();
        testUdpRecvFromEmpty();
        testUdpSendEmpty();
        testUdpRecvEmpty();
        testUdpSendToEmpty();
        testShutdownBoth();
        testShutdownReceive();
        testUdpCloseWhileWaiting();
        testMultipleAcceptors();
        testStopTokenWaitRead();
        testStopTokenWaitError();
        testStopTokenUdpRecv();
        testStopTokenUdpRecvFrom();
        testStopTokenAcceptorAccept();
        testIoContextOptionsBudgetInitClamp();
        testWaitWithPreCancelledToken();
#if BOOST_COROSIO_POSIX
        testConnectPendingNotFalselyCompleted();
        testWaitErrorPreexisting();
        testParkedReadDataBeforeReset();
        testWaitReadZeroLengthDatagram();
        testIoContextOptionsMaxEventsZero();
        testLocalStreamAssignWrongFamily();
        testLocalDgramAssignWrongType();
        testLocalStreamWaitErrorCancel();
        testLocalStreamWaitWrite();
        testLocalStreamScatterRead();
        testLocalStreamGatherWrite();
        testLocalDgramWaitErrorCancel();
        testLocalDgramWaitWrite();
        testLocalDgramRecvEmpty();
        testLocalDgramSendEmpty();
        testLocalDgramShutdownBoth();
        testLocalDgramShutdownReceive();
        testStopTokenLocalStreamRead();
        testLocalStreamWriteEAGAIN();
#if defined(__linux__)
        testErrorWaitSeesLaterUrgent();
        testParkedWriteSeesPeerHangup();
#endif
        testShutdownWithParkedOps();
        testNativeLocalAcceptorWaitClosedAndMovedFrom();
        testLargeTimeoutClamping();
        testRunOneIgnoresZeroHandlerWakeup();
        testSubMicrosecondTimerAndWaitOneBudget();
        testWaitReadClosedRawFdReturnsEbadf();
        testIpv6AcceptorBindsIpv4Loopback();
#endif
    }
};

// Reactor-only: io_uring is excluded because the testWriteEAGAIN
// pattern (SO_SNDBUF=1024 forced, 256KB transfer) interacts poorly
// with io_uring's POLLOUT-rearm cycle on TCP loopback — the same
// pattern in a minimal liburing reproducer takes ~15s where epoll
// finishes in <1s, which exceeds reasonable ctest timeouts. The
// code paths this file covers (reactor descriptor_state branches)
// don't exist in the io_uring proactor, so io_uring coverage isn't
// lost. See the note on COROSIO_REACTOR_BACKEND_TESTS in context.hpp.
COROSIO_REACTOR_BACKEND_TESTS(reactor_paths_test, "boost.corosio.reactor_paths")

} // namespace boost::corosio
