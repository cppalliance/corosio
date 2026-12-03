//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// IOCP paths no other suite drives: per-op cancellation hooks for the
// write/connect/wait directions, teardown with overlapped ops still in
// flight, close with a second handle to the socket open, assign
// validation, and the receive-direction shutdowns.

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/error.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/random_access_file.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

#include <boost/corosio/test/socket_pair.hpp>
#include "temp_path.hpp"

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

using test::temp_file;

namespace {

// A connected local-stream pair built through an acceptor, mirroring
// make_socket_pair; must not be called from inside a coroutine (it
// runs the context to completion).
std::pair<local_stream_socket, local_stream_socket>
make_local_pair(io_context& ioc, test::temp_socket_dir const& tmp)
{
    local_stream_acceptor acc(ioc);
    if (acc.open())
        throw std::runtime_error("acceptor open");
    if (acc.bind(test::must(make_local_endpoint(tmp.path()))))
        throw std::runtime_error("acceptor bind");
    if (acc.listen())
        throw std::runtime_error("acceptor listen");

    local_stream_socket client(ioc), server(ioc);
    if (client.open())
        throw std::runtime_error("client open");

    auto ex        = ioc.get_executor();
    auto connector = [](local_stream_socket& c,
                        corosio::local_endpoint ep) -> capy::task<> {
        auto [ec] = co_await c.connect(ep);
        BOOST_TEST(!ec);
    };
    auto accepter = [](local_stream_acceptor& a,
                       local_stream_socket& s) -> capy::task<> {
        auto [ec] = co_await a.accept(s);
        BOOST_TEST(!ec);
    };
    capy::run_async(ex)(
        connector(client, test::must(make_local_endpoint(tmp.path()))));
    capy::run_async(ex)(accepter(acc, server));
    ioc.run();
    ioc.restart();
    acc.close();
    return {std::move(server), std::move(client)};
}

// A second handle in this process to the socket `h` names, so closing
// `h` no longer closes the last one.
SOCKET
duplicate_socket(native_handle_type h)
{
    WSAPROTOCOL_INFOW info{};
    if (::WSADuplicateSocketW(
            static_cast<SOCKET>(h), ::GetCurrentProcessId(), &info) != 0)
        return INVALID_SOCKET;
    return ::WSASocketW(
        FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
        WSA_FLAG_OVERLAPPED);
}

} // namespace

struct iocp_paths_test
{
    void testStopCancelsLocalStreamOps()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();
        test::temp_socket_dir tmp;
        auto [s1, s2] = make_local_pair(ioc, tmp);

        // SO_SNDBUF of zero makes every overlapped send pend until the
        // peer reads, so the write is reliably in flight when the stop
        // arrives.
        test::must_ok(s1.set_option(socket_option::send_buffer_size(0)));

        std::stop_source ss;
        char big[65536] = {};
        char buf[8];
        std::error_code wec, wtec, rec;
        int done    = 0;
        auto writer = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.write_some(capy::const_buffer(big, sizeof(big)));
            std::ignore = n;
            wec         = ec;
            ++done;
        };
        auto waiter = [&]() -> capy::task<> {
            auto [ec] = co_await s1.wait(wait_type::read);
            wtec      = ec;
            ++done;
        };
        auto reader = [&]() -> capy::task<> {
            auto [ec, n] =
                co_await s1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
            std::ignore = n;
            rec         = ec;
            ++done;
        };
        auto stopper = [&]() -> capy::task<> {
            ss.request_stop();
            co_return;
        };
        capy::run_async(ex, ss.get_token())(writer());
        capy::run_async(ex, ss.get_token())(waiter());
        capy::run_async(ex, ss.get_token())(reader());
        capy::run_async(ex)(stopper());
        ioc.run();

        BOOST_TEST_EQ(done, 3);
        BOOST_TEST(wec == capy::cond::canceled);
        BOOST_TEST(wtec == capy::cond::canceled);
        BOOST_TEST(rec == capy::cond::canceled);
    }

    void testStopCancelsAcceptorWaits()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        tcp_acceptor tacc(ioc);
        BOOST_TEST(!tacc.open(family::v4));
        BOOST_TEST(!tacc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!tacc.listen());

        test::temp_socket_dir tmp;
        local_stream_acceptor lacc(ioc);
        BOOST_TEST(!lacc.open());
        BOOST_TEST(!lacc.bind(test::must(make_local_endpoint(tmp.path()))));
        BOOST_TEST(!lacc.listen());

        std::stop_source ss;
        std::error_code tec, lec;
        int done     = 0;
        auto twaiter = [&]() -> capy::task<> {
            auto [ec] = co_await tacc.wait(wait_type::read);
            tec       = ec;
            ++done;
        };
        auto lwaiter = [&]() -> capy::task<> {
            auto [ec] = co_await lacc.wait(wait_type::read);
            lec       = ec;
            ++done;
        };
        auto stopper = [&]() -> capy::task<> {
            ss.request_stop();
            co_return;
        };
        capy::run_async(ex, ss.get_token())(twaiter());
        capy::run_async(ex, ss.get_token())(lwaiter());
        capy::run_async(ex)(stopper());
        ioc.run();

        BOOST_TEST_EQ(done, 2);
        BOOST_TEST(tec == capy::cond::canceled);
        BOOST_TEST(lec == capy::cond::canceled);
    }

    void testAssignValidation()
    {
        io_context ioc(iocp);
        auto const invalid = detail::invalid_native_handle;

        // Validation runs only on a closed object; an open one reports
        // already_open first.
        tcp_socket t(ioc);
        BOOST_TEST(!!t.assign(invalid));
        BOOST_TEST(!t.is_open());

        // A datagram socket is the wrong type for a TCP stream slot.
        udp_socket u(ioc);
        BOOST_TEST(!u.open(family::v4));
        auto [ufd_ec, ufd] = u.release();
        BOOST_TEST(!ufd_ec);
        BOOST_TEST(!!t.assign(ufd));
        BOOST_TEST(!t.is_open());
        ::closesocket(static_cast<SOCKET>(ufd));

        BOOST_TEST(!t.open(family::v4));
        BOOST_TEST(t.assign(t.native_handle()) == error::already_open);
        BOOST_TEST(t.is_open());

        udp_socket u2(ioc);
        BOOST_TEST(!!u2.assign(invalid));
        BOOST_TEST(!u2.is_open());
        BOOST_TEST(!u2.open(family::v4));
        BOOST_TEST(u2.assign(u2.native_handle()) == error::already_open);

        // An AF_INET socket cannot back an AF_UNIX acceptor.
        test::temp_socket_dir tmp;
        local_stream_acceptor lacc(ioc);
        tcp_socket t2(ioc);
        BOOST_TEST(!t2.open(family::v4));
        auto [tfd_ec, tfd] = t2.release();
        BOOST_TEST(!tfd_ec);
        BOOST_TEST(!!lacc.assign(tfd));
        BOOST_TEST(!lacc.is_open());
        ::closesocket(static_cast<SOCKET>(tfd));

        BOOST_TEST(!lacc.open());
        BOOST_TEST(lacc.assign(lacc.native_handle()) == error::already_open);
    }

    // A socket in skip-on-success mode queues no packet for a
    // synchronous success, so every adopting type must refuse it and
    // leave it with the caller.
    void testAssignRejectsSkipOnSuccessSockets()
    {
        io_context ioc(iocp);

        auto skipping = [](int af, int type, int proto) {
            SOCKET s = ::WSASocketW(
                af, type, proto, nullptr, 0, WSA_FLAG_OVERLAPPED);
            BOOST_TEST(s != INVALID_SOCKET);
            BOOST_TEST(::SetFileCompletionNotificationModes(
                reinterpret_cast<HANDLE>(s),
                FILE_SKIP_COMPLETION_PORT_ON_SUCCESS));
            return s;
        };
        auto refused = [](auto& obj, SOCKET s) {
            BOOST_TEST(
                obj.assign(static_cast<native_handle_type>(s)) ==
                std::errc::operation_not_supported);
            BOOST_TEST(!obj.is_open());
            BOOST_TEST(::closesocket(s) == 0);
        };

        tcp_socket t(ioc);
        refused(t, skipping(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        tcp_acceptor ta(ioc);
        refused(ta, skipping(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        udp_socket u(ioc);
        refused(u, skipping(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        local_stream_socket l(ioc);
        refused(l, skipping(AF_UNIX, SOCK_STREAM, 0));
        local_stream_acceptor la(ioc);
        refused(la, skipping(AF_UNIX, SOCK_STREAM, 0));
    }

    // A stop that lands while a wait is being registered with the wait
    // reactor must still end it: the reactor may already have dropped
    // the cancel as one for an op it never parked.
    void testStopRacingWaitRegistration()
    {
        io_context ioc(iocp, 2);
        udp_socket u(ioc);
        BOOST_TEST(!u.open(family::v4));
        BOOST_TEST(!u.bind(endpoint(ipv4_address::loopback(), 0)));

        std::atomic<bool> quit{false};
        std::vector<std::thread> runners;
        for (int i = 0; i < 2; ++i)
            runners.emplace_back([&] {
                while (!quit.load())
                    std::ignore = ioc.run_one_for(std::chrono::milliseconds(5));
            });

        int lost = 0;
        for (int i = 0; i < 500; ++i)
        {
            std::stop_source ss;
            std::atomic<bool> done{false};
            capy::run_async(ioc.get_executor(), ss.get_token())(
                [](udp_socket& u, std::atomic<bool>& d) -> capy::task<> {
                    std::ignore = co_await u.wait(wait_type::error);
                    d = true;
                }(u, done));
            ss.request_stop();
            // Bounded only to fail rather than hang.
            for (int k = 0; k < 400 && !done.load(); ++k)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (!done.load())
            {
                ++lost;
                // The parked wait still refers to `done`: end it while
                // this iteration's locals are alive.
                u.close();
                for (int k = 0; k < 400 && !done.load(); ++k)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                break;
            }
        }
        BOOST_TEST_EQ(lost, 0);
        u.close();
        quit = true;
        for (auto& t : runners)
            t.join();
    }

    void testShutdownReceiveVariants()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        test::temp_socket_dir tmp;
        auto [l1, l2] = make_local_pair(ioc, tmp);
        BOOST_TEST(!l1.shutdown(shutdown_receive));

        udp_socket u1(ioc), u2(ioc);
        BOOST_TEST(!u1.open(family::v4));
        BOOST_TEST(!u2.open(family::v4));
        BOOST_TEST(!u1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!u2.bind(endpoint(ipv4_address::loopback(), 0)));

        bool ok   = false;
        auto task = [&]() -> capy::task<> {
            auto [cec] = co_await u1.connect(u2.local_endpoint());
            if (!cec && !u1.shutdown(shutdown_receive))
                ok = true;
        };
        capy::run_async(ex)(task());
        ioc.run();
        BOOST_TEST(ok);
    }

    void testZeroLengthUdpReceive()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        udp_socket u1(ioc), u2(ioc);
        BOOST_TEST(!u1.open(family::v4));
        BOOST_TEST(!u2.open(family::v4));
        BOOST_TEST(!u1.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!u2.bind(endpoint(ipv4_address::loopback(), 0)));

        bool done = false;
        std::error_code rec;
        std::size_t rn = 99;
        auto recv_task = [&]() -> capy::task<> {
            auto [cec]   = co_await u1.connect(u2.local_endpoint());
            std::ignore  = cec;
            auto [ec, n] = co_await u1.recv(capy::mutable_buffer(nullptr, 0));
            rec          = ec;
            rn           = n;
            done         = true;
        };
        auto send_task = [&]() -> capy::task<> {
            std::ignore = co_await u2.send_to(
                capy::const_buffer(nullptr, 0), u1.local_endpoint());
        };
        capy::run_async(ex)(recv_task());
        capy::run_async(ex)(send_task());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 0u);
    }

    void testResolverEmptyInputs()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        bool done = false;
        std::error_code fec;
        auto task = [&]() -> capy::task<> {
            auto [ec, res] = co_await r.resolve("", "");
            std::ignore    = res;
            fec            = ec;
            done           = true;
        };
        capy::run_async(ex)(task());
        ioc.run();

        BOOST_TEST(done);
        BOOST_TEST(!!fec);
    }

    void testReleasedAcceptorAccessors()
    {
        io_context ioc(iocp);
        auto const invalid = detail::invalid_native_handle;

        test::temp_socket_dir tmp;
        local_stream_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(test::must(make_local_endpoint(tmp.path()))));
        BOOST_TEST(!acc.listen());

        auto [fd_ec, fd] = acc.release();
        BOOST_TEST(!fd_ec);
        BOOST_TEST(fd != invalid);
        ::closesocket(static_cast<SOCKET>(fd));

        BOOST_TEST(acc.native_handle() == invalid);
        BOOST_TEST(
            acc.set_option(socket_option::reuse_address(true)) ==
            std::errc::bad_file_descriptor);
        auto [acc_gec, acc_gopt] =
            acc.get_option<socket_option::reuse_address>();
        BOOST_TEST(acc_gec == std::errc::bad_file_descriptor);
        BOOST_TEST(!acc_gopt.value());
    }

    void testTruncateWithoutCreate()
    {
        temp_file tmp("corosio_iocp_", "some existing content");
        io_context ioc(iocp);
        random_access_file f(ioc);
        BOOST_TEST(
            !f.open(tmp.path, file_base::write_only | file_base::truncate));
        auto [size_ec, size_n] = f.size();
        BOOST_TEST(!size_ec);
        BOOST_TEST_EQ(size_n, 0u);
        f.close();
    }

    // close() asks the wait reactor to drop the object's wait op even
    // when none was ever parked. Objects destroyed before the reactor
    // thread exists leave those asks queued; the first wait starts the
    // thread, which must not touch the dead ops (ASan catches it).
    void testStaleWaitCancelsFromDestroyedObjects()
    {
        io_context ioc(iocp);
        {
            tcp_acceptor a(ioc);
            std::ignore = a.open(family::v4);
            tcp_socket s(ioc);
            std::ignore = s.open(family::v4);
            udp_socket u(ioc);
            std::ignore = u.open(family::v4);
        }
        auto [s1, s2]      = test::must(test::make_socket_pair(ioc));
        std::error_code ec = std::make_error_code(std::errc::io_error);
        auto waiter        = [&]() -> capy::task<> {
            auto [e] = co_await s1.wait(wait_type::write);
            ec       = e;
        };
        capy::run_async(ioc.get_executor())(waiter());
        ioc.run();
        BOOST_TEST(!ec);
    }

    // release() cancels each op and then tries to unbind the socket from
    // the port. Every cancelled op must still report through the port,
    // or the op pins its object and run() never returns. Windows keeps a
    // socket with I/O outstanding bound, so such a socket stays on this
    // context's port.
    void testReleaseWithKernelOpsInFlight()
    {
        io_context ioc(iocp);
        auto ex       = ioc.get_executor();
        auto [r1, r2] = test::must(test::make_socket_pair(ioc));
        test::temp_socket_dir tmp;
        auto [l1, l2] = make_local_pair(ioc, tmp);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v4));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        tcp_socket peer(ioc);

        test::temp_socket_dir ltmp;
        local_stream_acceptor lacc(ioc);
        BOOST_TEST(!lacc.open());
        BOOST_TEST(!lacc.bind(test::must(make_local_endpoint(ltmp.path()))));
        BOOST_TEST(!lacc.listen());
        local_stream_socket lpeer(ioc);

        // Loopback connects to a closed port retry for seconds on
        // Windows, so the connect stays in flight.
        std::uint16_t closed_port = 0;
        {
            tcp_acceptor probe(ioc);
            BOOST_TEST(!probe.open(family::v4));
            BOOST_TEST(!probe.bind(endpoint(ipv4_address::loopback(), 0)));
            closed_port = probe.local_endpoint().port();
        }
        tcp_socket conn(ioc);
        BOOST_TEST(!conn.open(family::v4));

        udp_socket u(ioc);
        BOOST_TEST(!u.open(family::v4));
        BOOST_TEST(!u.bind(endpoint(ipv4_address::loopback(), 0)));

        std::error_code ec[6];
        int done = 0;
        char rbuf[8], lbuf[8], ubuf[8];
        endpoint from;
        auto read_r = [&]() -> capy::task<> {
            auto [e, n] =
                co_await r1.read_some(capy::mutable_buffer(rbuf, sizeof(rbuf)));
            std::ignore = n;
            ec[0]       = e;
            ++done;
        };
        auto accept_t = [&]() -> capy::task<> {
            auto [e] = co_await acc.accept(peer);
            ec[1]    = e;
            ++done;
        };
        auto connect_t = [&]() -> capy::task<> {
            auto [e] = co_await conn.connect(
                endpoint(ipv4_address::loopback(), closed_port));
            ec[2] = e;
            ++done;
        };
        auto recv_u = [&]() -> capy::task<> {
            auto [e, n] = co_await u.recv_from(
                capy::mutable_buffer(ubuf, sizeof(ubuf)), from);
            std::ignore = n;
            ec[3]       = e;
            ++done;
        };
        auto read_l = [&]() -> capy::task<> {
            auto [e, n] =
                co_await l1.read_some(capy::mutable_buffer(lbuf, sizeof(lbuf)));
            std::ignore = n;
            ec[4]       = e;
            ++done;
        };
        auto accept_l = [&]() -> capy::task<> {
            auto [e] = co_await lacc.accept(lpeer);
            ec[5]    = e;
            ++done;
        };
        capy::run_async(ex)(read_r());
        capy::run_async(ex)(accept_t());
        capy::run_async(ex)(connect_t());
        capy::run_async(ex)(recv_u());
        capy::run_async(ex)(read_l());
        capy::run_async(ex)(accept_l());
        std::ignore = ioc.poll();
        ioc.restart();
        BOOST_TEST_EQ(done, 0);

        auto release_of = [](auto& obj) {
            auto [rel_ec, rel_h] = obj.release();
            BOOST_TEST(!rel_ec);
            return rel_h;
        };
        native_handle_type released[] = {release_of(r1),   release_of(acc),
                                         release_of(conn), release_of(u),
                                         release_of(l1),   release_of(lacc)};

        std::ignore = ioc.run_for(std::chrono::seconds(30));
        BOOST_TEST_EQ(done, 6);
        for (auto const& e : ec)
            BOOST_TEST(e == capy::cond::canceled);

        for (auto h : released)
            ::closesocket(static_cast<SOCKET>(h));
    }

    // While the process holds a second handle to a socket,
    // closesocket() leaves the socket's pending requests in the kernel,
    // so close() must cancel them or their ops never complete.
    void testCloseCancelsWithSecondHandle()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        // No SO_LINGER: a zero-linger close resets the connection even
        // through a handle that is not the last, which would end the
        // op with no cancel at all.
        auto graceful_pair = [&] {
            return test::must(
                test::make_socket_pair<tcp_socket, tcp_acceptor, false>(ioc));
        };
        auto [r1, r2] = graceful_pair();
        auto [w1, w2] = graceful_pair();
        auto [s1, s2] = graceful_pair();

        // With no send buffer, a write larger than the peer's receive
        // window stays in flight while the peer never reads.
        test::must_ok(s1.set_option(socket_option::send_buffer_size(0)));
        std::vector<char> big(4 * 1024 * 1024);

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v4));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        tcp_socket peer(ioc);

        // A listener in conditional-accept mode that never accepts
        // leaves the SYN unanswered, so the connect stays in flight
        // until it times out some 20 seconds later.
        tcp_acceptor held(ioc);
        BOOST_TEST(!held.open(family::v4));
        BOOL const on = TRUE;
        BOOST_TEST(
            ::setsockopt(
                static_cast<SOCKET>(held.native_handle()), SOL_SOCKET,
                SO_CONDITIONAL_ACCEPT, reinterpret_cast<char const*>(&on),
                sizeof(on)) == 0);
        BOOST_TEST(!held.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!held.listen());
        tcp_socket conn(ioc);
        BOOST_TEST(!conn.open(family::v4));

        SOCKET const dups[] = {
            duplicate_socket(r1.native_handle()),
            duplicate_socket(w1.native_handle()),
            duplicate_socket(s1.native_handle()),
            duplicate_socket(acc.native_handle()),
            duplicate_socket(conn.native_handle())};
        for (SOCKET d : dups)
            BOOST_TEST(d != INVALID_SOCKET);

        std::error_code ec[5];
        int done = 0;
        char rbuf[8];
        auto read_t = [&]() -> capy::task<> {
            auto [e, n] =
                co_await r1.read_some(capy::mutable_buffer(rbuf, sizeof(rbuf)));
            std::ignore = n;
            ec[0]       = e;
            ++done;
        };
        auto wait_t = [&]() -> capy::task<> {
            auto [e] = co_await w1.wait(wait_type::read);
            ec[1]    = e;
            ++done;
        };
        auto write_t = [&]() -> capy::task<> {
            auto [e, n] = co_await s1.write_some(
                capy::const_buffer(big.data(), big.size()));
            std::ignore = n;
            ec[2]       = e;
            ++done;
        };
        auto accept_t = [&]() -> capy::task<> {
            auto [e] = co_await acc.accept(peer);
            ec[3]    = e;
            ++done;
        };
        auto connect_t = [&]() -> capy::task<> {
            auto [e] = co_await conn.connect(held.local_endpoint());
            ec[4]    = e;
            ++done;
        };
        capy::run_async(ex)(read_t());
        capy::run_async(ex)(wait_t());
        capy::run_async(ex)(write_t());
        capy::run_async(ex)(accept_t());
        capy::run_async(ex)(connect_t());
        std::ignore = ioc.poll();
        ioc.restart();
        BOOST_TEST_EQ(done, 0);

        r1.close();
        w1.close();
        s1.close();
        acc.close();
        conn.close();

        // Shorter than the connect's own timeout, which would end a
        // connect that close() left in the kernel.
        std::ignore = ioc.run_for(std::chrono::seconds(5));
        BOOST_TEST_EQ(done, 5);
        for (auto const& e : ec)
            BOOST_TEST(e == capy::cond::canceled);

        for (SOCKET d : dups)
            ::closesocket(d);
    }

    void testDestroyWithParkedSocketOps()
    {
        int resumed = 0;
        {
            io_context ioc(iocp);
            auto ex = ioc.get_executor();

            udp_socket u(ioc);
            std::ignore = u.open(family::v4);
            std::ignore = u.bind(endpoint(ipv4_address::loopback(), 0));

            tcp_acceptor tacc(ioc);
            std::ignore = tacc.open(family::v4);
            std::ignore = tacc.bind(endpoint(ipv4_address::loopback(), 0));
            std::ignore = tacc.listen();

            char buf[8];
            endpoint src;
            auto urecv = [&]() -> capy::task<> {
                std::ignore = co_await u.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), src);
                ++resumed;
            };
            auto uwait = [&]() -> capy::task<> {
                std::ignore = co_await u.wait(wait_type::read);
                ++resumed;
            };
            auto await_ = [&]() -> capy::task<> {
                std::ignore = co_await tacc.wait(wait_type::read);
                ++resumed;
            };
            capy::run_async(ex)(urecv());
            capy::run_async(ex)(uwait());
            capy::run_async(ex)(await_());
            std::ignore = ioc.run_one();
            std::ignore = ioc.run_one();
            std::ignore = ioc.run_one();
        }
        BOOST_TEST_EQ(resumed, 0);
    }

    void testDestroyWithParkedLocalOps()
    {
        int resumed = 0;
        test::temp_socket_dir tmp;
        {
            io_context ioc(iocp);
            auto ex       = ioc.get_executor();
            auto [s1, s2] = make_local_pair(ioc, tmp);

            test::temp_socket_dir tmp2;
            local_stream_acceptor lacc(ioc);
            std::ignore = lacc.open();
            std::ignore =
                lacc.bind(test::must(make_local_endpoint(tmp2.path())));
            std::ignore = lacc.listen();

            auto reader = [](local_stream_socket s,
                             int& count) -> capy::task<> {
                char b[8];
                std::ignore =
                    co_await s.read_some(capy::mutable_buffer(b, sizeof(b)));
                ++count;
            }(std::move(s1), resumed);
            auto lwait = [&]() -> capy::task<> {
                std::ignore = co_await lacc.wait(wait_type::read);
                ++resumed;
            };
            capy::run_async(ex)(std::move(reader));
            capy::run_async(ex)(lwait());
            std::ignore = ioc.run_one();
            std::ignore = ioc.run_one();
        }
        BOOST_TEST_EQ(resumed, 0);
    }

    void testDestroyWithParkedTcpStreamOps()
    {
        // Each socket has one wait slot, so the four ops need four
        // sockets: a read and a zero-byte-WSARecv read wait on one pair
        // (nothing is ever sent), and a write wait on a full send
        // buffer plus an error wait on a healthy socket, both parked in
        // the poll reactor, on the other.
        int resumed = 0;
        {
            io_context ioc(iocp);
            auto ex       = ioc.get_executor();
            auto [a1, a2] = test::must(test::make_socket_pair(ioc));
            auto [b1, b2] = test::must(test::make_socket_pair(ioc));

            // Fill b1's send buffer; b2 never reads.
            auto const raw = static_cast<SOCKET>(b1.native_handle());
            u_long nonblocking = 1;
            BOOST_TEST(::ioctlsocket(raw, FIONBIO, &nonblocking) == 0);
            std::vector<char> chunk(64 * 1024, 'x');
            while (::send(raw, chunk.data(), static_cast<int>(chunk.size()),
                       0) != SOCKET_ERROR)
            {
            }
            BOOST_TEST_EQ(::WSAGetLastError(), WSAEWOULDBLOCK);

            char buf[8];
            auto aread = [&]() -> capy::task<> {
                std::ignore =
                    co_await a1.read_some(capy::mutable_buffer(buf, sizeof(buf)));
                ++resumed;
            };
            auto await_read = [&]() -> capy::task<> {
                std::ignore = co_await a2.wait(wait_type::read);
                ++resumed;
            };
            auto await_write = [&]() -> capy::task<> {
                std::ignore = co_await b1.wait(wait_type::write);
                ++resumed;
            };
            auto await_error = [&]() -> capy::task<> {
                std::ignore = co_await b2.wait(wait_type::error);
                ++resumed;
            };
            capy::run_async(ex)(aread());
            capy::run_async(ex)(await_read());
            capy::run_async(ex)(await_write());
            capy::run_async(ex)(await_error());
            for (int i = 0; i < 4; ++i)
                std::ignore = ioc.run_one();
        }
        BOOST_TEST_EQ(resumed, 0);
    }

    void testConcurrentWsaInit()
    {
        constexpr int num_threads = 8;
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::atomic<int> ok{0};
        std::vector<std::thread> threads;
        threads.reserve(num_threads);

        for (int i = 0; i < num_threads; ++i)
        {
            threads.emplace_back([&] {
                ready.fetch_add(1, std::memory_order_release);
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();

                io_context ioc(iocp);
                tcp_socket s(ioc);
                if (!s.open(family::v4))
                    ok.fetch_add(1, std::memory_order_relaxed);
            });
        }

        while (ready.load(std::memory_order_acquire) < num_threads)
            std::this_thread::yield();
        go.store(true, std::memory_order_release);

        for (auto& t : threads)
            t.join();

        BOOST_TEST_EQ(ok.load(), num_threads);
    }

    // Reopening an acceptor and racing accept() with a cross-thread stop
    // must not race on listen_socket or pass a stale handle to CancelIoEx.
    void testAcceptStopRaceAfterReopen()
    {
        io_context ioc(iocp, 2);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v4));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        // Complete one cancelled accept so acc_.listen_socket is populated,
        // then close and reopen on a fresh socket handle.
        {
            std::stop_source ss;
            tcp_socket peer(ioc);
            std::error_code ec;
            auto accept_task = [&]() -> capy::task<> {
                auto [e] = co_await acc.accept(peer);
                ec       = e;
            };
            auto stop_task = [&]() -> capy::task<> {
                ss.request_stop();
                co_return;
            };
            capy::run_async(ex, ss.get_token())(accept_task());
            capy::run_async(ex)(stop_task());
            ioc.run();
            ioc.restart();
            BOOST_TEST(ec == capy::cond::canceled);
        }

        acc.close();
        BOOST_TEST(!acc.open(family::v4));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        ex.on_work_started();
        std::vector<std::thread> runners;
        for (int i = 0; i < 2; ++i)
            runners.emplace_back([&] { ioc.run(); });

        for (int i = 0; i < 50; ++i)
        {
            std::stop_source ss;
            tcp_socket peer(ioc);
            std::atomic<bool> done{false};
            capy::run_async(ex, ss.get_token())(
                [](tcp_acceptor& a, tcp_socket& p,
                   std::atomic<bool>& d) -> capy::task<> {
                    std::ignore = co_await a.accept(p);
                    d.store(true, std::memory_order_release);
                }(acc, peer, done));
            ss.request_stop();
            while (!done.load(std::memory_order_acquire))
                std::this_thread::yield();
            BOOST_TEST(done.load(std::memory_order_acquire));
        }

        acc.close();
        ex.on_work_finished();
        for (auto& t : runners)
            t.join();
    }

    // Racing close(), stop_source.request_stop(), and connect() completion
    // across worker threads must not race on socket_ or endpoints.
    void testSocketCloseStopConnectRace()
    {
        io_context ioc(iocp, 2);
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v4));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        auto const target_ep = acc.local_endpoint();

        ex.on_work_started();
        std::vector<std::thread> runners;
        for (int i = 0; i < 2; ++i)
            runners.emplace_back([&] { ioc.run(); });

        // Keep accepting connections in the background so ConnectEx completes.
        std::stop_source acc_ss;
        std::atomic<bool> acc_done{false};
        capy::run_async(ex, acc_ss.get_token())(
            [](tcp_acceptor& a, std::atomic<bool>& d) -> capy::task<> {
                for (;;)
                {
                    tcp_socket peer(a.context());
                    auto [ec] = co_await a.accept(peer);
                    if (ec)
                        break;
                }
                d.store(true, std::memory_order_release);
            }(acc, acc_done));

        for (int i = 0; i < 50; ++i)
        {
            tcp_socket sock(ioc);
            BOOST_TEST(!sock.open(family::v4));

            std::stop_source ss;
            std::atomic<bool> started{false};
            std::atomic<bool> done{false};
            auto conn_task = [&]() -> capy::task<> {
                auto aw = sock.connect(target_ep);
                started.store(true, std::memory_order_release);
                std::ignore = co_await std::move(aw);
                done.store(true, std::memory_order_release);
            };
            capy::run_async(ex, ss.get_token())(conn_task());

            while (!started.load(std::memory_order_acquire))
                std::this_thread::yield();

            std::thread stopper([&] { ss.request_stop(); });
            sock.close();
            stopper.join();

            while (!done.load(std::memory_order_acquire))
                std::this_thread::yield();
            BOOST_TEST(done.load(std::memory_order_acquire));
            BOOST_TEST(sock.local_endpoint() == endpoint{});
            BOOST_TEST(sock.remote_endpoint() == endpoint{});
        }

        acc_ss.request_stop();
        acc.close();
        while (!acc_done.load(std::memory_order_acquire))
            std::this_thread::yield();
        BOOST_TEST(acc_done.load(std::memory_order_acquire));

        ex.on_work_finished();
        for (auto& t : runners)
            t.join();
    }

    // Cancelling a parked signal_set::wait() must not leave a sticky
    // cancelled flag that immediately cancels the next wait().
    void testSignalCancelNotSticky()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();
        signal_set signals(ioc);
        BOOST_TEST(!signals.add(SIGINT));

        std::error_code ec1;
        int sig1 = -1;
        auto wait1 = [&]() -> capy::task<> {
            auto [ec, sig] = co_await signals.wait();
            ec1            = ec;
            sig1           = sig;
        };
        auto cancel1 = [&]() -> capy::task<> {
            signals.cancel();
            co_return;
        };
        capy::run_async(ex)(wait1());
        capy::run_async(ex)(cancel1());
        ioc.run();
        ioc.restart();

        BOOST_TEST(ec1 == capy::cond::canceled);
        BOOST_TEST_EQ(sig1, 0);

        std::error_code ec2;
        int sig2 = -1;
        auto wait2 = [&]() -> capy::task<> {
            auto [ec, sig] = co_await signals.wait();
            ec2            = ec;
            sig2           = sig;
        };
        auto raise2 = [&]() -> capy::task<> {
            std::raise(SIGINT);
            co_return;
        };
        capy::run_async(ex)(wait2());
        capy::run_async(ex)(raise2());
        ioc.run();

        BOOST_TEST(!ec2);
        BOOST_TEST_EQ(sig2, SIGINT);
    }

    // A dual-stack IPv6 UDP socket must be able to connect() to an IPv4
    // endpoint via IPv4-mapped IPv6 sockaddr conversion.
    void testDualStackUdpConnect()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        udp_socket u1(ioc), u2(ioc);
        BOOST_TEST(!u1.open(family::v6));
        BOOST_TEST(!u1.set_option(socket_option::v6_only(false)));
        BOOST_TEST(!u2.open(family::v4));
        BOOST_TEST(!u2.bind(endpoint(ipv4_address::loopback(), 0)));

        std::error_code cec;
        auto conn_task = [&]() -> capy::task<> {
            auto [ec] = co_await u1.connect(u2.local_endpoint());
            cec       = ec;
        };
        capy::run_async(ex)(conn_task());
        ioc.run();

        BOOST_TEST(!cec);
    }

    // Retrying connect() on the same socket after a failed ConnectEx must
    // not call bind() a second time and fail with WSAEINVAL.
    void testConnectRetryAfterRefused()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();

        // TCP retry
        {
            std::uint16_t closed_port = 0;
            {
                tcp_acceptor probe(ioc);
                BOOST_TEST(!probe.open(family::v4));
                BOOST_TEST(!probe.bind(endpoint(ipv4_address::loopback(), 0)));
                closed_port = probe.local_endpoint().port();
            }

            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open(family::v4));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());

            tcp_socket client(ioc), peer(ioc);
            BOOST_TEST(!client.open(family::v4));

            std::error_code ec1, ec2, aec;
            auto client_task = [&]() -> capy::task<> {
                auto [e1] = co_await client.connect(
                    endpoint(ipv4_address::loopback(), closed_port));
                ec1 = e1;
                auto [e2] = co_await client.connect(acc.local_endpoint());
                ec2 = e2;
                if (e2)
                    acc.close();
            };
            auto accept_task = [&]() -> capy::task<> {
                auto [e] = co_await acc.accept(peer);
                aec      = e;
            };
            capy::run_async(ex)(client_task());
            capy::run_async(ex)(accept_task());
            ioc.run();
            ioc.restart();

            BOOST_TEST(!!ec1);
            BOOST_TEST(ec1 != std::errc::invalid_argument);
            BOOST_TEST(!ec2);
            BOOST_TEST(!aec);
        }

        // Local stream retry
        {
            test::temp_socket_dir dead_tmp;
            test::temp_socket_dir live_tmp;

            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            BOOST_TEST(
                !acc.bind(test::must(make_local_endpoint(live_tmp.path()))));
            BOOST_TEST(!acc.listen());

            local_stream_socket client(ioc), peer(ioc);
            BOOST_TEST(!client.open());

            std::error_code ec1, ec2, aec;
            auto client_task = [&]() -> capy::task<> {
                auto [e1] = co_await client.connect(
                    test::must(make_local_endpoint(dead_tmp.path())));
                ec1 = e1;
                auto [e2] = co_await client.connect(
                    test::must(make_local_endpoint(live_tmp.path())));
                ec2 = e2;
                if (e2)
                    acc.close();
            };
            auto accept_task = [&]() -> capy::task<> {
                auto [e] = co_await acc.accept(peer);
                aec      = e;
            };
            capy::run_async(ex)(client_task());
            capy::run_async(ex)(accept_task());
            ioc.run();

            BOOST_TEST(!!ec1);
            BOOST_TEST(ec1 != std::errc::invalid_argument);
            BOOST_TEST(!ec2);
            BOOST_TEST(!aec);
        }
    }

    // Racing stop_token against accept(), connect(), and recv_from()
    // completions must agree on cancellation: a cancelled completion must
    // never leave mutated endpoints or an open accepted peer behind.
    void testCancelledCompletionDoesNotMutateEndpoints()
    {
        io_context ioc(iocp, 2);
        auto ex = ioc.get_executor();

        ex.on_work_started();
        std::vector<std::thread> runners;
        for (int i = 0; i < 2; ++i)
            runners.emplace_back([&] { ioc.run(); });

        // 1. recv_from() race: cancelled op must not overwrite source endpoint.
        {
            udp_socket u1(ioc), u2(ioc);
            BOOST_TEST(!u1.open(family::v4));
            BOOST_TEST(!u2.open(family::v4));
            BOOST_TEST(!u1.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!u2.bind(endpoint(ipv4_address::loopback(), 0)));
            auto const u1_ep = u1.local_endpoint();
            endpoint const sentinel(ipv4_address({192, 0, 2, 1}), 12345);

            for (int i = 0; i < 50; ++i)
            {
                std::stop_source ss;
                std::atomic<bool> done{false};
                std::error_code rec;
                endpoint src = sentinel;
                char rbuf[16]{};

                auto recv_task = [&]() -> capy::task<> {
                    auto [ec, n] = co_await u1.recv_from(
                        capy::mutable_buffer(rbuf, sizeof(rbuf)), src);
                    std::ignore = n;
                    rec         = ec;
                    done.store(true, std::memory_order_release);
                };
                capy::run_async(ex, ss.get_token())(recv_task());

                // Race a datagram send with a stop request.
                char const msg[4] = {'a', 'b', 'c', 'd'};
                std::atomic<bool> sent{false};
                auto send_task = [&]() -> capy::task<> {
                    std::ignore = co_await u2.send_to(
                        capy::const_buffer(msg, sizeof(msg)), u1_ep);
                    sent.store(true, std::memory_order_release);
                };
                capy::run_async(ex)(send_task());
                ss.request_stop();

                while (!done.load(std::memory_order_acquire) ||
                       !sent.load(std::memory_order_acquire))
                    std::this_thread::yield();
                BOOST_TEST(done.load(std::memory_order_acquire));
                if (rec == capy::cond::canceled)
                    BOOST_TEST(src == sentinel);
            }
        }

        // 2. accept() & connect() race: cancelled accept must not open peer,
        //    cancelled connect must not populate remote_endpoint().
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open(family::v4));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            auto const target_ep = acc.local_endpoint();

            for (int i = 0; i < 50; ++i)
            {
                tcp_socket client(ioc), peer(ioc);
                BOOST_TEST(!client.open(family::v4));

                std::stop_source ss_acc, ss_conn;
                std::atomic<bool> acc_done{false}, conn_done{false};
                std::error_code aec, cec;

                auto acc_task = [&]() -> capy::task<> {
                    auto [ec] = co_await acc.accept(peer);
                    aec       = ec;
                    acc_done.store(true, std::memory_order_release);
                };
                auto conn_task = [&]() -> capy::task<> {
                    auto [ec] = co_await client.connect(target_ep);
                    cec       = ec;
                    conn_done.store(true, std::memory_order_release);
                };
                capy::run_async(ex, ss_acc.get_token())(acc_task());
                capy::run_async(ex, ss_conn.get_token())(conn_task());

                ss_acc.request_stop();
                ss_conn.request_stop();

                while (!acc_done.load(std::memory_order_acquire) ||
                       !conn_done.load(std::memory_order_acquire))
                    std::this_thread::yield();
                BOOST_TEST(acc_done.load(std::memory_order_acquire));
                BOOST_TEST(conn_done.load(std::memory_order_acquire));

                if (aec == capy::cond::canceled)
                    BOOST_TEST(!peer.is_open());
                if (cec == capy::cond::canceled)
                    BOOST_TEST(client.remote_endpoint() == endpoint{});
            }
        }

        ex.on_work_finished();
        for (auto& t : runners)
            t.join();
    }

    // Invalid signal numbers must return invalid_argument without triggering
    // the Windows UCRT invalid-parameter abort in ::signal().
    void testInvalidSignalNumberRejected()
    {
        io_context ioc(iocp);
        signal_set signals(ioc);
        BOOST_TEST(signals.add(0) == std::errc::invalid_argument);
        BOOST_TEST(signals.add(1) == std::errc::invalid_argument);
        BOOST_TEST(signals.add(-1) == std::errc::invalid_argument);
        BOOST_TEST(signals.add(999) == std::errc::invalid_argument);
    }

    // Resolver synchronous/asynchronous error and loopback resolution paths.
    void testResolverLoopbackAndInvalid()
    {
        io_context ioc(iocp);
        auto ex = ioc.get_executor();
        resolver r(ioc);

        std::error_code ec1, ec2;
        bool has_results = false;
        auto res_task    = [&]() -> capy::task<> {
            auto [e1, r1] = co_await r.resolve("127.0.0.1", "80");
            ec1           = e1;
            has_results   = !r1.empty();
            auto [e2, r2] = co_await r.resolve("", "");
            std::ignore   = r2;
            ec2           = e2;
        };
        capy::run_async(ex)(res_task());
        ioc.run();

        BOOST_TEST(!ec1);
        BOOST_TEST(has_results);
        BOOST_TEST(!!ec2);
    }

    void run()
    {
        testConcurrentWsaInit();
        testAcceptStopRaceAfterReopen();
        testSocketCloseStopConnectRace();
        testSignalCancelNotSticky();
        testDualStackUdpConnect();
        testConnectRetryAfterRefused();
        testCancelledCompletionDoesNotMutateEndpoints();
        testInvalidSignalNumberRejected();
        testResolverLoopbackAndInvalid();
        testStopCancelsLocalStreamOps();
        testStopCancelsAcceptorWaits();
        testAssignValidation();
        testAssignRejectsSkipOnSuccessSockets();
        testStopRacingWaitRegistration();
        testShutdownReceiveVariants();
        testZeroLengthUdpReceive();
        testResolverEmptyInputs();
        testReleasedAcceptorAccessors();
        testTruncateWithoutCreate();
        testStaleWaitCancelsFromDestroyedObjects();
        testReleaseWithKernelOpsInFlight();
        testCloseCancelsWithSecondHandle();
        testDestroyWithParkedSocketOps();
        testDestroyWithParkedLocalOps();
        testDestroyWithParkedTcpStreamOps();
    }
};

TEST_SUITE(iocp_paths_test, "boost.corosio.iocp_paths");

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_IOCP
