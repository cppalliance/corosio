//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "must.hpp"
#include "temp_path.hpp"
#include "test_suite.hpp"
#include "valgrind.hpp"

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/backend.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/ipv6_address.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/native/detail/uring/uring_types.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <atomic>
#include <cstring>
#include <mutex>
#include <set>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <stop_token>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/un.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

// The coroutine tasks below take their state through by-value parameters
// (references to test-scope objects), never by lambda capture: a captured
// closure is a temporary destroyed at the end of the run_async statement,
// which the suspended coroutine would then read through a dangling `this`.

namespace boost::corosio {

// Exposes the io_uring scheduler's internal in-flight counter so the
// teardown-accounting test can assert it stays balanced.
struct uring_test_context : native_io_context<uring>
{
    std::int64_t inflight()
    {
        return static_cast<detail::uring_scheduler*>(sched_)->inflight();
    }
};

inline capy::task<>
noop_task()
{
    co_return;
}

// Reap completions nobody awaits, such as a cancelled arming's
// terminal CQE: poll() only pumps the ring while work is outstanding.
inline void
reap(native_io_context<uring>& ioc)
{
    for (int i = 0; i < 8; ++i)
    {
        capy::run_async(ioc.get_executor())(noop_task());
        ioc.restart();
        ioc.poll();
    }
    ioc.restart();
}

// A blocking loopback connect; completes from the listener's backlog.
inline int
raw_connect(std::uint16_t port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in sa{};
    sa.sin_family      = AF_INET;
    sa.sin_port        = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0)
    {
        ::close(fd);
        return -1;
    }
    return fd;
}

inline std::uint16_t
peer_port(tcp_socket const& s)
{
    return s.remote_endpoint().port();
}

inline std::uint16_t
local_port(int fd)
{
    sockaddr_in sa{};
    socklen_t len = sizeof(sa);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&sa), &len);
    return ntohs(sa.sin_port);
}

// Accept one connection through an accept that parks first, which
// leaves the listener armed with nobody waiting. Returns the client.
inline int
arm_listener(native_io_context<uring>& ioc, tcp_acceptor& acc)
{
    bool accepted = false;
    capy::run_async(ioc.get_executor())(
        [](tcp_acceptor& a, bool& done) -> capy::task<> {
            auto [ec, peer] = co_await a.accept();
            done            = !ec;
        }(acc, accepted));
    ioc.restart();
    ioc.poll();
    int c = raw_connect(acc.local_endpoint().port());
    for (int i = 0; i < 10000 && !accepted; ++i)
    {
        ioc.restart();
        ioc.poll();
    }
    ioc.restart();
    BOOST_TEST(accepted);
    return c;
}

// Return how many descriptors the process has open.
inline int
open_fds()
{
    int n = 0;
    for ([[maybe_unused]] auto const& e :
         std::filesystem::directory_iterator("/proc/self/fd"))
        ++n;
    return n;
}

// Exposes the family the socket renders its options with. As the most
// derived class it initializes the virtual io_object base itself.
struct family_probe_socket : tcp_socket
{
    explicit family_probe_socket(capy::execution_context& ctx)
        : io_object(handle(ctx, ctx.use_service<detail::uring_tcp_service>()))
    {
    }

    corosio::family impl_family() const noexcept
    {
        return static_cast<tcp_socket::implementation*>(h_.get())->family();
    }
};

// Exposes the underlying uring_tcp_acceptor so tests can latch
// closing_ (via abort_all()) while the descriptor is still open.
struct closing_probe_acceptor : tcp_acceptor
{
    explicit closing_probe_acceptor(capy::execution_context& ctx)
        : tcp_acceptor(ctx)
    {
    }

    detail::uring_tcp_acceptor* impl() noexcept
    {
        return static_cast<detail::uring_tcp_acceptor*>(h_.get());
    }
};

struct multishot_acceptor_test
{
    void testContextConstructs()
    {
        native_io_context<uring> ioc;
        BOOST_TEST(!ioc.stopped());
    }

    // Destroying an acceptor must leave uring_inflight_ balanced: the
    // multishot accept SQE and the cancel SQEs close submits are each
    // counted once and must each be uncounted by their CQEs. Shutdown
    // waits for the counter to drain, so a leak would hang teardown.
    void testCloseReapsArming()
    {
        uring_test_context ctx;

        // No io_uring SQEs are counted before any op is submitted.
        BOOST_TEST_EQ(ctx.inflight(), 0);

        {
            tcp_acceptor acc(ctx);
            BOOST_TEST(!acc.open());
            test::must_ok(acc.set_option(socket_option::reuse_address(true)));
            BOOST_TEST(!acc.bind(endpoint(0)));
            BOOST_TEST(!acc.listen());
            // Listening alone arms nothing.
            ctx.poll();
            BOOST_TEST_EQ(ctx.inflight(), 0);

            // A parked accept arms the multishot accept SQE (counted
            // once); poll() flushes it to the kernel.
            capy::run_async(ctx.get_executor())(
                [](tcp_acceptor& a) -> capy::task<> {
                    std::ignore = co_await a.accept();
                }(acc));
            ctx.restart();
            ctx.poll();
            BOOST_TEST(ctx.inflight() >= 1);
        }
        // acc destroyed: close cancelled the arming, whose terminal CQE
        // the run loop reaps. poll() only pumps the ring while work is
        // outstanding.
        auto ex = ctx.get_executor();
        for (int i = 0; i < 64 && ctx.inflight() != 0; ++i)
        {
            capy::run_async(ex)(noop_task());
            ctx.restart();
            ctx.poll();
        }

        // Every submitted SQE (the multishot accept plus the teardown
        // cancels) is now accounted for.
        BOOST_TEST_EQ(ctx.inflight(), 0);
    }

    // A connection a live arming delivers with no accept parked is
    // buffered in ready_fds_; a later accept() consumes it on the immediate
    // path instead of parking a waiter. The connection is driven to
    // completion first (its accept CQE buffers server-side), then a
    // separate run() posts the accept that consumes the buffered fd.
    void testAcceptBufferedConnection()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        endpoint local = acc.local_endpoint();
        int armer      = arm_listener(ioc, acc);

        int before = open_fds();
        tcp_socket client(ioc);
        bool connected = false;
        capy::run_async(ex)(
            [](tcp_socket& c, endpoint ep, bool& done) -> capy::task<> {
                auto [ec] = co_await c.connect(ep);
                done      = !ec;
            }(client, local, connected));
        ioc.run(); // connector completes; the server accept CQE buffers
        BOOST_TEST(connected);
        for (int i = 0; i < 10000 && open_fds() != before + 2; ++i)
        {
            capy::run_async(ex)(noop_task());
            ioc.restart();
            ioc.poll();
        }
        // The client and its buffered server side.
        BOOST_TEST_EQ(open_fds(), before + 2);

        ioc.restart();
        bool accepted = false;
        capy::run_async(ex)([](tcp_acceptor& a, bool& done) -> capy::task<> {
            auto [ec, peer] = co_await a.accept();
            done            = !ec && peer.is_open();
        }(acc, accepted));
        ioc.run(); // accept consumes the buffered fd
        BOOST_TEST(accepted);

        ::close(armer);
        client.close();
        acc.close();
    }

    // An accept parked before any connection arrives is matched by the
    // multishot delivery when the connection lands (the waiter-match path,
    // distinct from consuming a pre-buffered fd).
    void testAcceptParkedThenDelivered()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        endpoint local = acc.local_endpoint();

        bool accepted = false;
        capy::run_async(ex)([](tcp_acceptor& a, bool& done) -> capy::task<> {
            auto [ec, peer] = co_await a.accept();
            done            = !ec && peer.is_open();
        }(acc, accepted));
        // Park the accept without a connection present.
        for (int i = 0; i < 16; ++i)
            ioc.poll();
        BOOST_TEST(!accepted);

        tcp_socket client(ioc);
        capy::run_async(ex)([](tcp_socket& c, endpoint ep) -> capy::task<> {
            std::ignore = co_await c.connect(ep);
        }(client, local));
        for (int i = 0; i < 10000 && !accepted; ++i) // delivery matches waiter
            ioc.poll();
        BOOST_TEST(accepted);

        client.close();
        acc.close();
    }

    // Buffered connections never accepted must be closed when the acceptor
    // is destroyed (the ready_fds_ drain in the impl destructor).
    void testDestroyWithBufferedConnections()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();

        tcp_socket c1(ioc), c2(ioc);
        int armer = -1;
        int with  = 0;
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            test::must_ok(acc.set_option(socket_option::reuse_address(true)));
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            endpoint local = acc.local_endpoint();
            armer          = arm_listener(ioc, acc);
            int before     = open_fds();

            int connected    = 0;
            auto run_connect = [&](tcp_socket& c) {
                capy::run_async(ex)(
                    [](tcp_socket& s, endpoint ep, int& n) -> capy::task<> {
                        auto [ec] = co_await s.connect(ep);
                        if (!ec)
                            ++n;
                    }(c, local, connected));
            };
            run_connect(c1);
            run_connect(c2);
            ioc.run(); // both connect; both server accept CQEs buffer
            BOOST_TEST_EQ(connected, 2);
            // Both clients and the two connections taken for them.
            int const want = before + 4;
            for (int i = 0; i < 10000 && open_fds() != want; ++i)
            {
                capy::run_async(ex)(noop_task());
                ioc.restart();
                ioc.poll();
            }
            with = open_fds();
            BOOST_TEST_EQ(with, want);
            // acc destroyed here holding two buffered fds -> ready_fds_ drain.
        }
        // The listener closes at once; the buffered connections go when
        // the cancelled arming's completion releases the impl.
        reap(ioc);
        BOOST_TEST_EQ(open_fds(), with - 3);
        ::close(armer);
        c1.close();
        c2.close();
    }

    // Accept one connection through `acc` and report the peer port.
    static std::uint16_t
    accept_one(native_io_context<uring>& ioc, tcp_acceptor& acc)
    {
        tcp_socket peer(ioc);
        bool accepted = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, tcp_socket& p, bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(p);
                done      = !ec;
            }(acc, peer, accepted));
        for (int i = 0; i < 10000 && !accepted; ++i)
        {
            ioc.restart();
            ioc.poll();
        }
        ioc.restart();
        BOOST_TEST(accepted);
        return accepted ? peer_port(peer) : 0;
    }

    // A released listener keeps its backlog but not what the acceptor
    // already took from it: once the acceptor listens again, it
    // accepts only from its new descriptor, even while the released
    // one still has connections queued.
    void testReleaseThenRelisten()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        // The release meets a live arming holding a connection it took.
        int armer  = arm_listener(ioc, acc);
        int before = open_fds();
        int taken  = raw_connect(acc.local_endpoint().port());
        BOOST_TEST_GE(taken, 0);
        for (int i = 0; i < 10000 && open_fds() != before + 2; ++i)
        {
            capy::run_async(ex)(noop_task());
            ioc.restart();
            ioc.poll();
        }
        BOOST_TEST_EQ(open_fds(), before + 2);
        // The fd shows before its completion is reaped; reap it so the
        // release finds it queued rather than still in the ring.
        reap(ioc);

        auto [rel_ec, released] = acc.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST_GE(released, 0);
        BOOST_TEST_EQ(open_fds(), before + 1);

        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        int stale = raw_connect(local_port(released));
        int fresh = raw_connect(acc.local_endpoint().port());
        BOOST_TEST_GE(stale, 0);
        BOOST_TEST_GE(fresh, 0);

        BOOST_TEST_EQ(accept_one(ioc, acc), local_port(fresh));

        // The released descriptor still holds its own connection.
        int got = ::accept4(released, nullptr, nullptr, SOCK_NONBLOCK);
        BOOST_TEST_GE(got, 0);

        ::close(got);
        ::close(stale);
        ::close(fresh);
        ::close(taken);
        ::close(armer);
        ::close(released);
        acc.close();
        reap(ioc);
    }

    // Assigning right after a close, while the cancelled arming's
    // terminal completion is still unreaped, moves accepting to the new
    // descriptor, and a re-listen on it leaves accepting working.
    void testAssignReplacesArming()
    {
        native_io_context<uring> ioc;

        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        int armer = arm_listener(ioc, acc);

        int nfd =
            ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        sockaddr_in sa{};
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        BOOST_TEST_EQ(
            ::bind(nfd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
        BOOST_TEST_EQ(::listen(nfd, 16), 0);
        acc.close();
        BOOST_TEST(!acc.assign(nfd));
        BOOST_TEST(!acc.listen());

        // Each accept parks before its connection, so it arrives through
        // an arming of the new descriptor.
        for (int i = 0; i < 3; ++i)
            ::close(arm_listener(ioc, acc));

        ::close(armer);
        acc.close();
        reap(ioc);
    }

    // Close on one thread races deliveries and terminal completions
    // being dispatched on another.
    void testCloseRacesDispatch()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();
        {
            tcp_acceptor warm(ioc);
        }

        std::stop_source keep;
        capy::run_async(ex, keep.get_token())([]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::seconds(60));
        }());
        std::thread runner([&] { ioc.run(); });

        for (int i = 0; i < 200; ++i)
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!acc.listen());
            // A parked accept arms the listener; the next connection
            // is delivered while the close runs.
            auto const port = acc.local_endpoint().port();
            // Shared, so an accept the guard gave up on can still
            // complete after this iteration's frame is gone.
            auto accepted = std::make_shared<std::atomic<bool>>(false);
            capy::run_async(ex)(
                [](tcp_acceptor& a,
                   std::shared_ptr<std::atomic<bool>> done) -> capy::task<> {
                    auto [ec, peer] = co_await a.accept();
                    done->store(true);
                }(acc, accepted));
            int c0 = raw_connect(port);
            for (int k = 0; k < 10'000'000 && !accepted->load(); ++k)
                std::this_thread::yield();
            BOOST_TEST(accepted->load());
            int c = raw_connect(port);
            if (i % 2)
                acc.close();
            ::close(c0);
            ::close(c);
        }

        keep.request_stop();
        runner.join();
    }

    // A dual-stack listener takes an IPv4 client on an IPv6 socket, so
    // the accepted socket's family is the listener's, not the peer's.
    void testAcceptedSocketTakesListenerFamily()
    {
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open(family::v6));
        test::must_ok(acc.set_option(socket_option::v6_only(false)));
        BOOST_TEST(!acc.bind(endpoint(ipv6_address::any(), 0)));
        BOOST_TEST(!acc.listen());
        int client = raw_connect(acc.local_endpoint().port());
        BOOST_TEST_GE(client, 0);

        family_probe_socket server(ioc);
        bool accepted = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, tcp_socket& s, bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                done      = !ec;
            }(acc, server, accepted));
        ioc.run();
        BOOST_TEST(accepted);
        BOOST_TEST(server.impl_family() == family::v6);

        server.close();
        if (client >= 0)
            ::close(client);
        acc.close();
    }

    // The family follows each open, and a closed socket reports what
    // one never opened does.
    void testSocketFamilyFollowsOpen()
    {
        native_io_context<uring> ioc;
        family_probe_socket never(ioc);
        family_probe_socket s(ioc);

        BOOST_TEST(!s.open(family::v4));
        BOOST_TEST(s.impl_family() == family::v4);
        s.close();
        BOOST_TEST(s.impl_family() == never.impl_family());

        BOOST_TEST(!s.open(family::v6));
        BOOST_TEST(s.impl_family() == family::v6);
        s.close();
        BOOST_TEST(s.impl_family() == never.impl_family());
    }

    // Fill every free descriptor number below the highest open one, so
    // the kernel hands out `next_free` and the numbers above it next.
    // Returns the placeholders, for the caller to close.
    static std::vector<int> fill_fd_holes(int open_fd, int& next_free)
    {
        int top = 0;
        for (auto const& e :
             std::filesystem::directory_iterator("/proc/self/fd"))
        {
            int const fd = std::stoi(e.path().filename().string());
            if (fd > top)
                top = fd;
        }
        std::vector<int> held;
        for (;;)
        {
            int d = ::dup(open_fd);
            if (d < 0 || d >= top)
            {
                next_free = d;
                if (d >= 0)
                    ::close(d);
                return held;
            }
            held.push_back(d);
        }
    }

    // Run one pass of the loop, which pumps the ring only while work
    // is outstanding.
    static void poll_once(native_io_context<uring>& ioc)
    {
        capy::run_async(ioc.get_executor())(noop_task());
        ioc.restart();
        ioc.poll();
    }

    // Accept `count` connections, returning how many succeeded.
    static int
    accept_n(native_io_context<uring>& ioc, tcp_acceptor& acc, int count)
    {
        int accepted = 0;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, int n, int& done) -> capy::task<> {
                for (int i = 0; i < n; ++i)
                {
                    auto [ec, peer] = co_await a.accept();
                    if (ec)
                        co_return;
                    ++done;
                }
            }(acc, count, accepted));
        ioc.restart();
        std::ignore = ioc.run_for(std::chrono::seconds(5));
        ioc.restart();
        return accepted;
    }

    // A listener nobody accepts from leaves its connections in the
    // kernel backlog.
    void testUnclaimedConnectionsStayInBacklog()
    {
        constexpr int n = 32;
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));

        int before = open_fds();
        std::vector<int> clients;
        for (int i = 0; i < n; ++i)
        {
            clients.push_back(raw_connect(acc.local_endpoint().port()));
            BOOST_TEST_GE(clients.back(), 0);
            poll_once(ioc);
        }
        BOOST_TEST_EQ(open_fds() - before, n);

        BOOST_TEST_EQ(accept_n(ioc, acc, n), n);

        for (int c : clients)
            ::close(c);
        acc.close();
        reap(ioc);
    }

    // Once an accept has armed the listener, connections that arrive
    // with no accept waiting are taken only up to a bound, and none is
    // lost when accepting resumes.
    void testUnclaimedConnectionsBounded()
    {
        constexpr int n = 64;
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));

        // An accept that parks before its connection arrives arms the
        // listener.
        bool accepted = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, bool& done) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                done            = !ec;
            }(acc, accepted));
        ioc.poll();
        int first = raw_connect(acc.local_endpoint().port());
        BOOST_TEST_GE(first, 0);
        for (int i = 0; i < 10000 && !accepted; ++i)
            poll_once(ioc);
        BOOST_TEST(accepted);

        // Each connection is taken before the next arrives, up to the
        // bound, so none piles up in the backlog to be taken in one
        // kernel pass.
        int before = open_fds();
        std::vector<int> clients;
        for (int i = 0; i < n; ++i)
        {
            clients.push_back(raw_connect(acc.local_endpoint().port()));
            BOOST_TEST_GE(clients.back(), 0);
            int const want = i < 16 ? i + 1 : 16;
            for (int k = 0; k < 10000 &&
                 open_fds() - before - static_cast<int>(clients.size()) < want;
                 ++k)
                poll_once(ioc);
            poll_once(ioc);
        }
        for (int i = 0; i < 8; ++i)
            poll_once(ioc);
        // The acceptor stops at 16; the cancel lands a pass later.
        int taken = open_fds() - before - n;
        BOOST_TEST_GE(taken, 16);
        BOOST_TEST_LE(taken, 20);

        BOOST_TEST_EQ(accept_n(ioc, acc, n), n);

        ::close(first);
        for (int c : clients)
            ::close(c);
        acc.close();
        reap(ioc);
    }

    // At the descriptor limit every accept fails at once. With nobody
    // waiting, the acceptor must go quiet instead of re-arming into
    // the same failure; a later accept, once descriptors are free,
    // still gets its connection.
    void testDescriptorLimitGoesQuiet()
    {
        // Valgrind keeps the descriptor limit to itself, so the kernel
        // never sees the lowered one.
        if (test::running_under_valgrind())
            return;
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));

        // Clients are created before the limit drops and connect after
        // it.
        std::vector<int> clients;
        for (int i = 0; i < 8; ++i)
            clients.push_back(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        sockaddr_in sa{};
        sa.sin_family       = AF_INET;
        sa.sin_port         = htons(acc.local_endpoint().port());
        sa.sin_addr.s_addr  = htonl(INADDR_LOOPBACK);
        auto connect_client = [&](int c) {
            BOOST_TEST_EQ(
                ::connect(c, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
        };

        // The kernel reads the limit when it takes the arming's entry,
        // so the limit drops before the accept that arms. The limit
        // caps descriptor numbers, so the holes below the highest open
        // one are filled first; then the accept's own connection and
        // one more fit under it.
        int next_free = -1;
        struct close_holes
        {
            std::vector<int> fds;
            ~close_holes()
            {
                for (int fd : fds)
                    ::close(fd);
            }
        } holes{
            fill_fd_holes(static_cast<int>(acc.native_handle()), next_free)};
        BOOST_TEST_GE(next_free, 0);
        if (next_free < 0)
            return;
        rlimit old{};
        BOOST_TEST_EQ(::getrlimit(RLIMIT_NOFILE, &old), 0);
        // Later suites share the process.
        struct restore_limit
        {
            rlimit saved;
            ~restore_limit()
            {
                ::setrlimit(RLIMIT_NOFILE, &saved);
            }
        } restore{old};
        rlimit low   = old;
        low.rlim_cur = static_cast<rlim_t>(next_free) + 2;
        BOOST_TEST_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);

        tcp_socket first(ioc);
        bool accepted = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, tcp_socket& p, bool& done) -> capy::task<> {
                auto [ec] = co_await a.accept(p);
                done      = !ec;
            }(acc, first, accepted));
        ioc.poll();
        connect_client(clients[0]);
        for (int i = 0; i < 10000 && !accepted; ++i)
            poll_once(ioc);
        BOOST_TEST(accepted);
        for (std::size_t i = 1; i < clients.size(); ++i)
            connect_client(clients[i]);

        // A parked timer keeps the loop waiting on the ring. Once the
        // deliveries the limit allows have run, nothing is left to
        // complete; a re-arm loop would never let it go idle.
        std::stop_source stop_timer;
        capy::run_async(
            ioc.get_executor(), stop_timer.get_token())([]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::seconds(60));
        }());
        ioc.restart();
        int ran = 0;
        while (ran < 1000 && ioc.run_one_for(std::chrono::milliseconds(50)))
            ++ran;
        BOOST_TEST_LT(ran, 1000);
        stop_timer.request_stop();
        ioc.restart();
        std::ignore = ioc.run_for(std::chrono::seconds(5));

        // Accepting until the limit bites, holding each socket open.
        std::error_code limited;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, std::error_code& out) -> capy::task<> {
                std::vector<tcp_socket> held;
                for (;;)
                {
                    auto [ec, peer] = co_await a.accept();
                    if (ec)
                    {
                        out = ec;
                        co_return;
                    }
                    held.push_back(std::move(peer));
                }
            }(acc, limited));
        ioc.restart();
        std::ignore = ioc.run_for(std::chrono::seconds(5));
        BOOST_TEST_EQ(::setrlimit(RLIMIT_NOFILE, &old), 0);
        BOOST_TEST(limited == std::errc::too_many_files_open);

        first.close();
        ioc.restart();
        BOOST_TEST_NE(accept_one(ioc, acc), 0);

        for (int c : clients)
            ::close(c);
        acc.close();
        reap(ioc);
    }

    // A read wait does not arm the listener: the connection that
    // completes it stays in the backlog for a native accept.
    void testReadWaitLeavesBacklog()
    {
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));

        bool ready = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, bool& done) -> capy::task<> {
                auto [ec] = co_await a.wait(wait_type::read);
                done      = !ec;
            }(acc, ready));
        ioc.poll();
        BOOST_TEST(!ready);

        int before = open_fds();
        int c      = raw_connect(acc.local_endpoint().port());
        for (int i = 0; i < 10000 && !ready; ++i)
            poll_once(ioc);
        BOOST_TEST(ready);
        // The client only.
        BOOST_TEST_EQ(open_fds(), before + 1);

        int fd = ::accept4(acc.native_handle(), nullptr, nullptr, 0);
        BOOST_TEST_GE(fd, 0);
        if (fd >= 0)
            ::close(fd);

        ::close(c);
        acc.close();
        reap(ioc);
    }

    // Connections taken from a listener belong to it: after a close,
    // a reopened acceptor that is not yet listening has none to give.
    void testReopenDropsOldConnections()
    {
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));
        int armer = arm_listener(ioc, acc);

        // A read wait completes once the connection is queued; the
        // descriptor count alone shows it before it is reaped.
        int c      = raw_connect(acc.local_endpoint().port());
        bool ready = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, bool& done) -> capy::task<> {
                auto [ec] = co_await a.wait(wait_type::read);
                done      = !ec;
            }(acc, ready));
        for (int i = 0; i < 10000 && !ready; ++i)
            poll_once(ioc);
        BOOST_TEST(ready);

        acc.close();
        BOOST_TEST(!acc.open());

        std::error_code aec;
        bool done = false;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, std::error_code& out, bool& d) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                out             = ec;
                d               = true;
            }(acc, aec, done));
        ioc.restart();
        std::ignore = ioc.run_for(std::chrono::seconds(2));
        BOOST_TEST(done);
        BOOST_TEST(aec == std::errc::invalid_argument);

        ::close(armer);
        ::close(c);
        acc.close();
        reap(ioc);
    }

    // Accepts run one at a time, as the acceptor requires, but resume
    // on any of several threads while connections arrive in bursts and
    // some parked accepts are cancelled from another thread. Every
    // connection must be accepted exactly once.
    void testMultiThreadedAcceptStress()
    {
        constexpr int bursts = 12;
        constexpr int burst  = 20;
        constexpr int total  = bursts * burst;

        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0), 512);
        auto const port = acc.local_endpoint().port();

        std::stop_source keep;
        capy::run_async(ex, keep.get_token())([]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::seconds(60));
        }());
        std::vector<std::thread> runners;
        for (int i = 0; i < 4; ++i)
            runners.emplace_back([&] { ioc.run(); });

        std::mutex m;
        std::set<std::uint16_t> seen;
        int duplicates = 0;
        std::atomic<int> accepted{0};

        // Start one accept and wait for it; cancel it from this thread
        // when asked. Returns false if it never completed.
        auto one = [&](bool cancel) {
            std::stop_source ss;
            // Shared, so a stuck accept that the final close completes
            // does not write into a returned frame.
            auto done = std::make_shared<std::atomic<bool>>(false);
            capy::run_async(ex, ss.get_token())(
                [](tcp_acceptor& a, std::mutex& mx,
                   std::set<std::uint16_t>& ports, int& dups,
                   std::atomic<int>& n,
                   std::shared_ptr<std::atomic<bool>> d) -> capy::task<> {
                    auto [ec, peer] = co_await a.accept();
                    if (!ec)
                    {
                        std::lock_guard lk(mx);
                        if (!ports.insert(peer.remote_endpoint().port()).second)
                            ++dups;
                        n.fetch_add(1);
                    }
                    d->store(true);
                }(acc, m, seen, duplicates, accepted, done));
            if (cancel)
                ss.request_stop();
            // A safety net only: a stuck accept fails the test.
            auto const deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!done->load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            return done->load();
        };

        std::vector<int> clients;
        bool stuck = false;
        for (int b = 0; b < bursts && !stuck; ++b)
        {
            for (int i = 0; i < burst; ++i)
                clients.push_back(raw_connect(port));
            // Fewer accepts than connections, some cancelled, so the
            // queue fills, the arming stops at its bound, and later
            // accepts drain what it left behind.
            for (int i = 0; i < burst / 2 && !stuck; ++i)
                stuck = !one(i % 3 == 0);
        }
        for (int i = 0; i < 4 * total && accepted.load() < total && !stuck; ++i)
            stuck = !one(false);

        BOOST_TEST(!stuck);
        BOOST_TEST_EQ(accepted.load(), total);
        BOOST_TEST_EQ(duplicates, 0);
        BOOST_TEST_EQ(static_cast<int>(seen.size()), total);

        acc.close();
        keep.request_stop();
        for (auto& t : runners)
            t.join();
        for (int c : clients)
            ::close(c);
    }

    // The local-stream acceptor shares the base: nothing is taken
    // before an accept arms it, and once armed it stops at the bound
    // without losing a connection.
    void testLocalStreamBounded()
    {
        native_io_context<uring> ioc;
        test::temp_socket_dir tmp;
        local_stream_acceptor acc(
            ioc, test::must(make_local_endpoint(tmp.path())));

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(
            addr.sun_path, std::string(tmp.path()).c_str(),
            sizeof(addr.sun_path) - 1);
        auto connect_local = [&] {
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            BOOST_TEST_EQ(
                ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                0);
            return fd;
        };
        auto accept_local = [&](int count) {
            int n = 0;
            capy::run_async(ioc.get_executor())(
                [](local_stream_acceptor& a, int want,
                   int& got) -> capy::task<> {
                    for (int i = 0; i < want; ++i)
                    {
                        auto [ec, peer] = co_await a.accept();
                        if (ec)
                            co_return;
                        ++got;
                    }
                }(acc, count, n));
            ioc.restart();
            std::ignore = ioc.run_for(std::chrono::seconds(5));
            ioc.restart();
            return n;
        };

        std::vector<int> clients;
        int before = open_fds();
        for (int i = 0; i < 8; ++i)
        {
            clients.push_back(connect_local());
            poll_once(ioc);
        }
        BOOST_TEST_EQ(open_fds() - before, 8);

        // Drain the backlog, then one accept parks and arms.
        BOOST_TEST_EQ(accept_local(8), 8);
        bool armed = false;
        capy::run_async(ioc.get_executor())(
            [](local_stream_acceptor& a, bool& d) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                d               = !ec;
            }(acc, armed));
        ioc.poll();
        clients.push_back(connect_local());
        for (int i = 0; i < 10000 && !armed; ++i)
            poll_once(ioc);
        BOOST_TEST(armed);

        constexpr int n = 40;
        before          = open_fds();
        for (int i = 0; i < n; ++i)
        {
            clients.push_back(connect_local());
            int const have = static_cast<int>(i) + 1;
            int const want = i < 16 ? i + 1 : 16;
            for (int k = 0; k < 10000 && open_fds() - before - have < want; ++k)
                poll_once(ioc);
            poll_once(ioc);
        }
        for (int i = 0; i < 8; ++i)
            poll_once(ioc);
        int taken = open_fds() - before - n;
        BOOST_TEST_GE(taken, 16);
        BOOST_TEST_LE(taken, 20);

        BOOST_TEST_EQ(accept_local(n), n);

        for (int c : clients)
            ::close(c);
        acc.close();
        reap(ioc);
    }

    // Multiple connections delivered by a single multishot arming must
    // each report their own peer endpoint, not the last peer in the
    // batch (GitHub #435).
    void testMultishotBatchDistinctPeers()
    {
        native_io_context<uring> ioc;
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0));
        auto const port = acc.local_endpoint().port();

        // Park one accept and deliver a connection so the multishot
        // accept SQE stays armed in the kernel.
        int armer = arm_listener(ioc, acc);

        auto connect_from = [port](char const* src) -> std::pair<int, endpoint> {
            int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            BOOST_TEST_GE(fd, 0);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            BOOST_TEST_EQ(::inet_pton(AF_INET, src, &a.sin_addr), 1);
            BOOST_TEST_EQ(
                ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)), 0);
            sockaddr_in d{};
            d.sin_family = AF_INET;
            d.sin_port   = htons(port);
            BOOST_TEST_EQ(::inet_pton(AF_INET, "127.0.0.1", &d.sin_addr), 1);
            BOOST_TEST_EQ(
                ::connect(fd, reinterpret_cast<sockaddr*>(&d), sizeof(d)), 0);
            sockaddr_in bound{};
            socklen_t len = sizeof(bound);
            BOOST_TEST_EQ(
                ::getsockname(
                    fd, reinterpret_cast<sockaddr*>(&bound), &len),
                0);
            ipv4_address::bytes_type bytes{};
            std::memcpy(bytes.data(), &bound.sin_addr, 4);
            return {fd, endpoint(ipv4_address(bytes), ntohs(bound.sin_port))};
        };

        auto [c1, ep1] = connect_from("127.0.0.2");
        auto [c2, ep2] = connect_from("127.0.0.3");
        auto [c3, ep3] = connect_from("127.0.0.4");

        // Let the single armed multishot SQE accept all three before
        // any accept() consumes them.
        reap(ioc);

        std::set<endpoint> expected{ep1, ep2, ep3};
        std::set<endpoint> actual;
        capy::run_async(ioc.get_executor())(
            [](tcp_acceptor& a, std::set<endpoint>& out) -> capy::task<> {
                for (int i = 0; i < 3; ++i)
                {
                    auto [ec, peer] = co_await a.accept();
                    BOOST_TEST(!ec);
                    if (!ec)
                        out.insert(peer.remote_endpoint());
                }
            }(acc, actual));
        ioc.restart();
        ioc.run();

        BOOST_TEST_EQ(actual.size(), expected.size());
        BOOST_TEST(actual == expected);

        ::close(c1);
        ::close(c2);
        ::close(c3);
        ::close(armer);
        acc.close();
        reap(ioc);
    }

    // An unnamed Unix domain client must not truncate the address of a
    // subsequent named client accepted on the same multishot arming
    // (GitHub #435).
    void testLocalStreamUnnamedThenNamedPeer()
    {
        native_io_context<uring> ioc;
        test::temp_socket_dir tmp_srv;
        test::temp_socket_dir tmp_cli;
        std::string const srv_path = tmp_srv.path();
        std::string const cli_path = tmp_cli.path();

        local_stream_acceptor acc(
            ioc, test::must(make_local_endpoint(srv_path)));

        sockaddr_un srv_addr{};
        srv_addr.sun_family = AF_UNIX;
        std::strncpy(
            srv_addr.sun_path, srv_path.c_str(), sizeof(srv_addr.sun_path) - 1);

        // Park an accept to arm multishot, then connect an unnamed
        // client so the arming stays live after delivering it.
        bool first_done = false;
        capy::run_async(ioc.get_executor())(
            [](local_stream_acceptor& a, bool& done) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                BOOST_TEST(!ec);
                BOOST_TEST(peer.remote_endpoint().empty());
                done = !ec;
            }(acc, first_done));
        ioc.restart();
        ioc.poll();

        int unnamed_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        BOOST_TEST_GE(unnamed_fd, 0);
        BOOST_TEST_EQ(
            ::connect(
                unnamed_fd, reinterpret_cast<sockaddr*>(&srv_addr),
                sizeof(srv_addr)),
            0);
        for (int i = 0; i < 10000 && !first_done; ++i)
        {
            ioc.restart();
            ioc.poll();
        }
        BOOST_TEST(first_done);

        // Now connect a named client while the same arming is active.
        int named_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        BOOST_TEST_GE(named_fd, 0);
        sockaddr_un cli_addr{};
        cli_addr.sun_family = AF_UNIX;
        std::strncpy(
            cli_addr.sun_path, cli_path.c_str(), sizeof(cli_addr.sun_path) - 1);
        BOOST_TEST_EQ(
            ::bind(
                named_fd, reinterpret_cast<sockaddr*>(&cli_addr),
                sizeof(cli_addr)),
            0);
        BOOST_TEST_EQ(
            ::connect(
                named_fd, reinterpret_cast<sockaddr*>(&srv_addr),
                sizeof(srv_addr)),
            0);

        std::string got_path;
        capy::run_async(ioc.get_executor())(
            [](local_stream_acceptor& a, std::string& out) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                BOOST_TEST(!ec);
                if (!ec)
                    out = std::string(peer.remote_endpoint().path());
            }(acc, got_path));
        ioc.restart();
        ioc.run();

        BOOST_TEST_EQ(got_path, cli_path);

        ::close(named_fd);
        ::close(unnamed_fd);
        acc.close();
        reap(ioc);
    }

    // Entering dispatch_or_queue's parking path after closing_ is
    // latched (e.g. via abort_all() or a concurrent close/release)
    // must complete the accept with canceled instead of parking a
    // waiter that start_multishot() refuses to arm (GitHub #449).
    void testAcceptWhileClosingCompletesCanceled()
    {
        uring_test_context ctx;
        auto ex = ctx.get_executor();

        closing_probe_acceptor acc(ctx);
        BOOST_TEST(!acc.open());
        test::must_ok(acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());

        acc.impl()->abort_all();

        bool done = false;
        std::error_code accept_ec;
        capy::run_async(ex)(
            [](tcp_acceptor& a, bool& finished,
               std::error_code& out) -> capy::task<> {
                auto [ec, peer] = co_await a.accept();
                out             = ec;
                finished        = true;
            }(acc, done, accept_ec));

        ctx.restart();
        std::ignore = ctx.run_for(std::chrono::milliseconds(500));
        BOOST_TEST(done);
        BOOST_TEST(accept_ec == capy::cond::canceled);

        acc.close();
        reap(ctx);
        BOOST_TEST_EQ(ctx.inflight(), 0);
    }

    // Two concurrent accept() waiters where the head waiter's
    // stop_source races with an incoming connection must still deliver
    // the connection to the second waiter instead of stalling it.
    void testCancelledHeadWaiterDoesNotStallSecondWaiter()
    {
        native_io_context<uring> ioc;
        auto ex = ioc.get_executor();
        tcp_acceptor acc(ioc, endpoint(ipv4_address::loopback(), 0), 512);
        auto const port = acc.local_endpoint().port();

        std::stop_source keep;
        capy::run_async(ex, keep.get_token())([]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::seconds(60));
        }());
        std::thread runner([&] { ioc.run(); });

        bool stalled = false;
        for (int i = 0; i < 100 && !stalled; ++i)
        {
            std::stop_source ss1;
            std::stop_source ss2;
            auto d1       = std::make_shared<std::atomic<bool>>(false);
            auto d2       = std::make_shared<std::atomic<bool>>(false);
            auto accepted = std::make_shared<std::atomic<int>>(0);

            capy::run_async(ex, ss1.get_token())(
                [](tcp_acceptor& a, std::shared_ptr<std::atomic<bool>> done,
                   std::shared_ptr<std::atomic<int>> ok) -> capy::task<> {
                    auto [ec, peer] = co_await a.accept();
                    if (!ec)
                        ok->fetch_add(1, std::memory_order_relaxed);
                    done->store(true, std::memory_order_release);
                }(acc, d1, accepted));

            capy::run_async(ex, ss2.get_token())(
                [](tcp_acceptor& a, std::shared_ptr<std::atomic<bool>> done,
                   std::shared_ptr<std::atomic<int>> ok) -> capy::task<> {
                    auto [ec, peer] = co_await a.accept();
                    if (!ec)
                        ok->fetch_add(1, std::memory_order_relaxed);
                    done->store(true, std::memory_order_release);
                }(acc, d2, accepted));

            std::this_thread::sleep_for(std::chrono::microseconds(200));

            // Race cancelling the head waiter with an incoming connection.
            std::thread canceller([&] { ss1.request_stop(); });
            int c1 = raw_connect(port);
            canceller.join();

            // Wait briefly for the first connection to be delivered.
            auto const deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (accepted->load(std::memory_order_relaxed) == 0 &&
                   std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();

            if (accepted->load(std::memory_order_relaxed) == 0)
            {
                stalled = true;
                ss2.request_stop();
            }
            else
            {
                // If w1 won the connection before cancellation, connect a
                // second client so w2 also completes cleanly.
                int c2 = -1;
                if (!d2->load(std::memory_order_acquire))
                    c2 = raw_connect(port);
                auto const d2_deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(2);
                while ((!d1->load(std::memory_order_acquire) ||
                        !d2->load(std::memory_order_acquire)) &&
                       std::chrono::steady_clock::now() < d2_deadline)
                    std::this_thread::yield();
                if (!d1->load(std::memory_order_acquire) ||
                    !d2->load(std::memory_order_acquire))
                {
                    stalled = true;
                    ss2.request_stop();
                }
                if (c2 >= 0)
                    ::close(c2);
            }
            if (c1 >= 0)
                ::close(c1);
        }

        BOOST_TEST(!stalled);

        acc.close();
        keep.request_stop();
        runner.join();
    }

    void run()
    {
        testContextConstructs();
        testAcceptedSocketTakesListenerFamily();
        testSocketFamilyFollowsOpen();
        testCloseReapsArming();
        testAcceptBufferedConnection();
        testAcceptParkedThenDelivered();
        testDestroyWithBufferedConnections();
        testReleaseThenRelisten();
        testAssignReplacesArming();
        testCloseRacesDispatch();
        testUnclaimedConnectionsStayInBacklog();
        testUnclaimedConnectionsBounded();
        testDescriptorLimitGoesQuiet();
        testReadWaitLeavesBacklog();
        testReopenDropsOldConnections();
        testLocalStreamBounded();
        testMultishotBatchDistinctPeers();
        testLocalStreamUnnamedThenNamedPeer();
        testAcceptWhileClosingCompletesCanceled();
        testCancelledHeadWaiterDoesNotStallSecondWaiter();
        testMultiThreadedAcceptStress();
    }
};

TEST_SUITE(
    multishot_acceptor_test, "boost.corosio.native.uring.multishot_acceptor");

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_URING
