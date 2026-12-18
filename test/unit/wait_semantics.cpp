//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// What completes a readiness wait, the same on every backend. Each row
// puts a socket into a state and checks the read, write and error waits
// against it, once with the state set before the wait starts and once
// with the wait already parked. The reference is Linux poll() readiness,
// and every wait completes with no error.

#include <boost/corosio/wait_type.hpp>

#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/native/native_tcp_socket.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>

#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <thread>
#include <utility>

#if BOOST_COROSIO_POSIX
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#if BOOST_COROSIO_HAS_URING
#include <liburing.h>
#endif

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "wait_helpers.hpp"

namespace boost::corosio {
namespace {

using test::record_wait;
using test::wait_result;

enum class outcome
{
    ready,
    pending,
    skip
};

struct expectation
{
    // Indexed by wait_type.
    outcome by_kind[3];

    outcome for_kind(wait_type k) const noexcept
    {
        return by_kind[static_cast<std::size_t>(k)];
    }
};

enum class event
{
    data,             // the peer sends a byte
    peer_fin,         // the peer shuts down its send direction
    peer_reset,       // the peer closes with a zero linger
    urgent,           // the peer sends an out-of-band byte
    shut_rd,          // this side shuts down its receive direction
    shut_wr,          // this side shuts down its send direction
    shut_both,        // this side shuts down both directions
    shut_wr_peer_fin, // each side shuts down its send direction
    refused,          // the peer closes, then this side sends to it
};

struct row
{
    std::string_view name;
    event what;
    expectation want;
};

constexpr auto R = outcome::ready;
constexpr auto P = outcome::pending;
constexpr auto S = outcome::skip;

// Read on urgent data: kernels differ on whether the urgent byte counts
// as readable. Write on data: the peer's byte reaches this side's
// receive buffer and never touches its full send buffer, so there is
// nothing for the write wait to see either way.
constexpr row tcp_rows[] = {
    {"data", event::data, {R, S, P}},
    {"peer_fin", event::peer_fin, {R, P, P}},
    {"peer_reset", event::peer_reset, {R, R, R}},
    {"urgent", event::urgent, {S, S, R}},
    {"shut_rd", event::shut_rd, {R, P, P}},
    {"shut_wr", event::shut_wr, {P, R, P}},
    {"shut_both", event::shut_both, {R, R, R}},
    {"shut_wr_peer_fin", event::shut_wr_peer_fin, {R, R, R}},
};

// Linux reports no room on a full AF_UNIX socket after its own send
// shutdown, where TCP reports it writable, so that cell carries no
// contract.
constexpr row local_rows[] = {
    {"data", event::data, {R, S, P}},
    {"peer_fin", event::peer_fin, {R, P, P}},
    {"shut_rd", event::shut_rd, {R, P, P}},
    {"shut_wr", event::shut_wr, {P, S, P}},
    {"shut_both", event::shut_both, {R, R, R}},
    {"shut_wr_peer_fin", event::shut_wr_peer_fin, {R, R, R}},
};

// A datagram socket can always send, so its write wait has nothing to
// show. Windows is not asked about an ICMP refusal.
constexpr row udp_rows[] = {
    {"data", event::data, {R, S, P}},
    {"shut_rd", event::shut_rd, {R, S, P}},
    {"shut_both", event::shut_both, {R, S, R}},
#if BOOST_COROSIO_POSIX
    {"refused", event::refused, {R, S, R}},
#endif
};

constexpr wait_type all_kinds[] = {
    wait_type::read, wait_type::write, wait_type::error};

constexpr char const* kind_names[] = {"read", "write", "error"};

template<class Socket>
void
send_native(Socket& s, bool urgent)
{
    char const byte = 'x';
#if BOOST_COROSIO_POSIX
    int flags = urgent ? MSG_OOB : 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
    BOOST_TEST_EQ(
        ::send(static_cast<int>(s.native_handle()), &byte, 1, flags), 1);
#else
    BOOST_TEST_EQ(
        ::send(
            static_cast<SOCKET>(s.native_handle()), &byte, 1,
            urgent ? MSG_OOB : 0),
        1);
#endif
}

// A setup step that must succeed; names the step if it does not.
void
setup_ok(std::error_code ec, char const* step)
{
    if (ec)
        test_suite::log << "  setup failed: " << step << ": " << ec.message()
                        << '\n';
    test::must_ok(ec);
}

template<class Socket>
void
apply(event e, Socket& s, Socket& peer)
{
    switch (e)
    {
    case event::data:
        send_native(peer, false);
        break;
    case event::peer_fin:
        setup_ok(peer.shutdown(shutdown_send), "peer shutdown send");
        break;
    case event::peer_reset:
        setup_ok(peer.set_option(socket_option::linger(true, 0)), "linger");
        peer.close();
        break;
    case event::urgent:
        send_native(peer, true);
        break;
    case event::shut_rd:
        setup_ok(s.shutdown(shutdown_receive), "shutdown receive");
        break;
    case event::shut_wr:
        setup_ok(s.shutdown(shutdown_send), "shutdown send");
        break;
    case event::shut_both:
        setup_ok(s.shutdown(shutdown_both), "shutdown both");
        break;
    case event::shut_wr_peer_fin:
        setup_ok(s.shutdown(shutdown_send), "shutdown send");
        setup_ok(peer.shutdown(shutdown_send), "peer shutdown send");
        break;
    case event::refused:
        peer.close();
        send_native(s, false);
        break;
    }
}

/** Return true if poll() reports the socket ready for a wait of `k`.

    Any reported event counts, as it does for the wait: a hangup or an
    error makes every direction ready.
*/
template<class Socket>
bool
kernel_reports_ready(Socket& s, wait_type k)
{
#if BOOST_COROSIO_POSIX
    ::pollfd p{};
    p.fd     = static_cast<int>(s.native_handle());
    p.events = k == wait_type::read ? POLLIN
        : k == wait_type::write     ? POLLOUT
                                    : POLLPRI;
    return ::poll(&p, 1, 0) == 1;
#else
    std::ignore = s;
    std::ignore = k;
    return false;
#endif
}

// The table is Linux's poll(), and Windows is held to it too. Elsewhere
// on POSIX the running kernel decides each cell: the reactors report
// what its poll() reports, and kernels differ (macOS reports a closed
// receive side to an urgent-data poll, FreeBSD 15 no hangup for a
// both-ways shut AF_UNIX socket, and both drain a send buffer on their
// own).
#if BOOST_COROSIO_POSIX && !defined(__linux__)
constexpr bool kernel_decides = true;
#else
constexpr bool kernel_decides = false;
#endif

/** Check that a wait completes with no error exactly when it should.

    A wait that should stay pending is left pending, for the caller to
    end; one that should complete is run until it does.
*/
template<class Socket>
bool
verdict(
    io_context& ioc,
    [[maybe_unused]] Socket& s,
    [[maybe_unused]] wait_type k,
    wait_result const& r,
    outcome want)
{
    bool ready = want == outcome::ready;
    if constexpr (kernel_decides)
    {
        test::settle(ioc);
        ready = kernel_reports_ready(s, k);
    }
    else if (!ready)
    {
        test::settle(ioc);
    }
    if (ready)
    {
        test::pump_until(ioc, r.done);
        return BOOST_TEST(r.done) && BOOST_TEST(!r.ec);
    }
    return BOOST_TEST(!r.done);
}

// End a wait that is still pending, by cancel. Where the kernel decides,
// its readiness can land between the verdict and the cancel.
template<class Socket>
bool
end_pending(io_context& ioc, Socket& s, wait_result& r)
{
    if (r.done)
        return true;
    s.cancel();
    test::pump_until(ioc, r.done);
    return BOOST_TEST(r.done) &&
        BOOST_TEST(
            r.ec == capy::cond::canceled || (kernel_decides && !r.ec));
}

/** Return true if a wait that was to park found the socket ready.

    The kernel reporting readiness already, as a send buffer that drains
    on its own does, leaves nothing to park on: no cell to test.
*/
template<class Socket>
bool
nothing_to_park_on(Socket& s, wait_type k, wait_result const& r)
{
    return kernel_decides && r.done && !r.ec && kernel_reports_ready(s, k);
}

void
report(
    bool ok,
    char const* socket,
    std::string_view state,
    wait_type k,
    bool parked)
{
    if (!ok)
        test_suite::log << "  failed cell: " << socket << ' ' << state << ' '
                        << kind_names[static_cast<std::size_t>(k)]
                        << (parked ? " parked" : " start") << '\n';
}

#if BOOST_COROSIO_HAS_URING
/** Return true if io_uring reports POLLRDHUP to polls that did not ask.

    Some kernels add it to every poll request. Once the receive side
    closes it stays set, so a write or error wait completes at once.
    A poll that is ready when submitted completes inside the submit, so
    peeking right after it tells the two kernels apart.
*/
bool
uring_reports_unasked_rdhup()
{
    static bool const leaks = [] {
        int sv[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
            return false;
        ::shutdown(sv[1], SHUT_WR);
        bool result = false;
        ::io_uring ring;
        if (::io_uring_queue_init(2, &ring, 0) == 0)
        {
            ::io_uring_prep_poll_add(
                ::io_uring_get_sqe(&ring), sv[0], POLLPRI);
            ::io_uring_submit(&ring);
            ::io_uring_cqe* cqe = nullptr;
            result = ::io_uring_peek_cqe(&ring, &cqe) == 0 &&
                (cqe->res & POLLRDHUP) != 0;
            ::io_uring_queue_exit(&ring);
        }
        ::close(sv[0]);
        ::close(sv[1]);
        return result;
    }();
    return leaks;
}
#endif

// A pair whose send buffer is to be filled has its buffers pinned small
// before the handshake, or some kernels keep growing the window.
std::pair<tcp_socket, tcp_socket>
make_tcp_pair(io_context& ioc, bool to_fill)
{
    if (to_fill)
        return test::make_backpressured_pair(ioc);
    auto [a, b] = test::must(test::make_socket_pair(ioc));
    return {std::move(a), std::move(b)};
}

// The native socket runs the same rows, so both APIs keep one contract.
template<auto Backend>
std::pair<native_tcp_socket<Backend>, native_tcp_socket<Backend>>
make_native_tcp_pair(io_context& ioc, bool to_fill)
{
    return test::make_backpressured_pair<native_tcp_socket<Backend>>(
        ioc, to_fill);
}

std::pair<local_stream_socket, local_stream_socket>
make_local_pair(io_context& ioc, bool /*to_fill*/)
{
    local_stream_socket a(ioc);
    local_stream_socket b(ioc);
    setup_ok(connect_pair(a, b), "connect_pair");
    return {std::move(a), std::move(b)};
}

// Two datagram sockets on loopback, each connected to the other.
std::pair<udp_socket, udp_socket>
make_udp_pair(io_context& ioc, bool /*to_fill*/)
{
    udp_socket a(ioc);
    udp_socket b(ioc);
    setup_ok(a.open(), "udp open");
    setup_ok(b.open(), "udp open");
    setup_ok(a.bind(endpoint(ipv4_address::loopback(), 0)), "udp bind");
    setup_ok(b.bind(endpoint(ipv4_address::loopback(), 0)), "udp bind");
    std::error_code aec, bec;
    bool adone = false, bdone = false;
    auto connector = [](udp_socket& s, endpoint ep, std::error_code& out,
                        bool& done) -> capy::task<> {
        auto [ec] = co_await s.connect(ep);
        out       = ec;
        done      = true;
    };
    capy::run_async(ioc.get_executor())(
        connector(a, b.local_endpoint(), aec, adone));
    capy::run_async(ioc.get_executor())(
        connector(b, a.local_endpoint(), bec, bdone));
    test::pump_until(ioc, adone);
    test::pump_until(ioc, bdone);
    BOOST_TEST(adone && bdone);
    setup_ok(aec, "udp connect");
    setup_ok(bec, "udp connect");
    return {std::move(a), std::move(b)};
}

} // namespace

namespace {

/** Abort, naming the cell, when one takes longer than two minutes.

    A hang otherwise ends only when CI kills the job, hours later and
    with no output; this turns it into a crash whose log names the cell.
*/
class hang_watch
{
    std::mutex mutex_;
    std::condition_variable cv_;
    std::string cell_;
    std::chrono::steady_clock::time_point since_;
    bool stop_ = false;
    std::thread thread_;

    void watch()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_)
        {
            cv_.wait_for(lock, std::chrono::seconds(5));
            if (!stop_ && !cell_.empty() &&
                std::chrono::steady_clock::now() - since_ >
                    std::chrono::minutes(2))
            {
                std::fprintf(
                    stderr, "wait_semantics: hung in cell: %s\n",
                    cell_.c_str());
                std::fflush(stderr);
                std::abort();
            }
        }
    }

public:
    hang_watch() : thread_([this] { watch(); }) {}

    ~hang_watch()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    hang_watch(hang_watch const&)            = delete;
    hang_watch& operator=(hang_watch const&) = delete;

    /// Record that the cell `name` starts now.
    void enter(std::string name)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cell_  = std::move(name);
        since_ = std::chrono::steady_clock::now();
    }
};

std::string
cell_name(
    char const* socket,
    std::string_view state,
    wait_type k,
    bool parked)
{
    std::string name = socket;
    name += ' ';
    name += state;
    name += ' ';
    name += kind_names[static_cast<std::size_t>(k)];
    name += parked ? " parked" : " start";
    return name;
}

} // namespace

template<auto Backend>
struct wait_semantics_test
{
    hang_watch watch_;

    // A platform that never stalls a send buffer skips the write cells;
    // count them, so a regression there cannot pass by testing nothing.
    int write_cells_run_     = 0;
    int write_cells_skipped_ = 0;

    using backend_type = std::remove_const_t<decltype(Backend)>;

    static constexpr bool is_uring =
#if BOOST_COROSIO_HAS_URING
        std::is_same_v<backend_type, uring_t>;
#else
        false;
#endif

    // Urgent data that arrives after a wait was armed does not wake an
    // io_uring poll request, though poll() reports it.
    static constexpr bool urgent_parked_ok = !is_uring;

    // On a kernel whose io_uring reports POLLRDHUP to every poll, a
    // closed receive side completes the write and error waits too.
    static bool rdhup_completes(event e, wait_type k)
    {
#if BOOST_COROSIO_HAS_URING
        if constexpr (is_uring)
            return (e == event::peer_fin || e == event::shut_rd) &&
                k != wait_type::read && uring_reports_unasked_rdhup();
#endif
        std::ignore = e;
        std::ignore = k;
        return false;
    }

    template<class MakePair>
    void run_cell(
        MakePair make,
        char const* socket,
        row const& r,
        wait_type k,
        bool parked)
    {
        auto want = r.want.for_kind(k);
        if (want == outcome::skip)
            return;
        // Where the kernel decides, poll() cannot judge urgent data: macOS
        // select reports some that its poll() does not, and a kqueue
        // filter is not woken for it.
        if (r.what == event::urgent &&
            (kernel_decides || (parked && !urgent_parked_ok)))
            return;
        if (rdhup_completes(r.what, k))
            want = outcome::ready;

        watch_.enter(cell_name(socket, r.name, k, parked));
        io_context ioc(Backend);
        auto [s, peer] = make(ioc, k == wait_type::write);

        // A write wait has nothing to wait for until the send buffer
        // is full; a platform that never stalls has no cell to test.
        if (k == wait_type::write)
        {
            if (test::fill_send_buffer(s.native_handle()) == 0)
            {
                ++write_cells_skipped_;
                return;
            }
            ++write_cells_run_;
        }

        wait_result res;
        if (!parked)
            apply(r.what, s, peer);
        capy::run_async(ioc.get_executor())(record_wait(s, k, res));
        if (parked)
        {
            test::park(ioc);
            if (nothing_to_park_on(s, k, res))
                return;
            if (!BOOST_TEST(!res.done))
            {
                report(false, socket, r.name, k, parked);
                return;
            }
            apply(r.what, s, peer);
        }
        bool const ok = verdict(ioc, s, k, res, want);
        report(end_pending(ioc, s, res) && ok, socket, r.name, k, parked);
    }

    template<class MakePair, std::size_t N>
    void run_rows(MakePair make, char const* socket, row const (&rows)[N])
    {
        for (auto const& r : rows)
            for (auto k : all_kinds)
                for (bool parked : {false, true})
                    run_cell(make, socket, r, k, parked);
    }

    void testTcp()
    {
        run_rows(make_tcp_pair, "tcp", tcp_rows);
    }

    void testNativeTcp()
    {
        run_rows(make_native_tcp_pair<Backend>, "native_tcp", tcp_rows);
    }

    void testLocalStream()
    {
        run_rows(make_local_pair, "local_stream", local_rows);
    }

    void testUdp()
    {
        run_rows(make_udp_pair, "udp", udp_rows);
    }

    // Linux reports a stream socket that never connected as hung up,
    // so every wait completes; elsewhere on POSIX the kernel decides.
    // Windows does not tell such a socket from one whose connect, made
    // on the native handle, is still in flight, so there every wait
    // stays pending rather than report a connect that has not finished.
    template<class Socket>
    void checkUnconnected(char const* socket)
    {
#if BOOST_COROSIO_POSIX
        auto const want = outcome::ready;
#else
        auto const want = outcome::pending;
#endif
        for (auto k : all_kinds)
        {
            watch_.enter(cell_name(socket, "unconnected", k, false));
            io_context ioc(Backend);
            Socket s(ioc);
            setup_ok(s.open(), "open unconnected");
            wait_result res;
            capy::run_async(ioc.get_executor())(record_wait(s, k, res));
            bool const ok = verdict(ioc, s, k, res, want);
            report(
                end_pending(ioc, s, res) && ok, socket, "unconnected", k,
                false);
        }
    }

    void testUnconnected()
    {
        checkUnconnected<tcp_socket>("tcp");
        checkUnconnected<local_stream_socket>("local_stream");
    }

    // A refused connect leaves the socket with a pending error: every
    // wait started while the connect is in flight completes once it
    // fails, and leaves the error for the connect to report.
    void testFailedConnect()
    {
        for (auto k : all_kinds)
        {
            watch_.enter(cell_name("tcp", "failed_connect", k, false));
            io_context ioc(Backend);

            // A port bound and not listening refuses a connect, and stays
            // ours, so a test running beside this one cannot listen on it
            // and take the connection. macOS drops the SYN instead, so on
            // the BSD kernels the port is freed first.
            tcp_acceptor closed(ioc);
            setup_ok(closed.open(), "acceptor open");
            setup_ok(
                closed.bind(endpoint(ipv4_address::loopback(), 0)),
                "acceptor bind");
            auto const port = closed.local_endpoint().port();
            if constexpr (kernel_decides)
                closed.close();

            tcp_socket s(ioc);
            setup_ok(s.open(), "connector open");

            std::error_code connect_ec;
            bool connect_done = false;
            auto connector    = [&]() -> capy::task<> {
                auto [ec] =
                    co_await s.connect(endpoint(ipv4_address::loopback(), port));
                connect_ec   = ec;
                connect_done = true;
            };

            wait_result res;
            capy::run_async(ioc.get_executor())(connector());
            capy::run_async(ioc.get_executor())(record_wait(s, k, res));
            bool const ok = verdict(ioc, s, k, res, outcome::ready);
            // The connect finishes before any cancel, which would end it
            // too.
            test::pump_until(ioc, connect_done);
            BOOST_TEST(connect_done);
            BOOST_TEST(connect_ec == std::errc::connection_refused);
            report(
                end_pending(ioc, s, res) && ok, "tcp", "failed_connect", k,
                false);
        }
    }

    // Waits of different kinds pend side by side: data completes the
    // read wait alone, and a shutdown of both directions the rest.
    template<class MakePair>
    void checkKindsTogether(MakePair make, char const* socket)
    {
        watch_.enter(std::string(socket) + " together");
        io_context ioc(Backend);
        auto [s, peer] = make(ioc, true);
        if (test::fill_send_buffer(s.native_handle()) == 0)
            return;

        wait_result rd, wr, er;
        auto ex = ioc.get_executor();
        capy::run_async(ex)(record_wait(s, wait_type::read, rd));
        capy::run_async(ex)(record_wait(s, wait_type::write, wr));
        capy::run_async(ex)(record_wait(s, wait_type::error, er));
        test::park(ioc);
        BOOST_TEST(!rd.done);
        BOOST_TEST(!wr.done || nothing_to_park_on(s, wait_type::write, wr));
        BOOST_TEST(!er.done);

        auto cell = [&](wait_result const& r, wait_type k, outcome want,
                        char const* state) {
            report(verdict(ioc, s, k, r, want), socket, state, k, true);
        };
        watch_.enter(std::string(socket) + " together data");
        apply(event::data, s, peer);
        cell(rd, wait_type::read, R, "together data");
        cell(wr, wait_type::write, P, "together data");
        cell(er, wait_type::error, P, "together data");

        watch_.enter(std::string(socket) + " together shut_both");
        apply(event::shut_both, s, peer);
        cell(wr, wait_type::write, R, "together shut_both");
        cell(er, wait_type::error, R, "together shut_both");

        end_pending(ioc, s, rd);
        end_pending(ioc, s, wr);
        end_pending(ioc, s, er);
    }

    void testKindsTogether()
    {
        checkKindsTogether(make_tcp_pair, "tcp");
        checkKindsTogether(make_local_pair, "local_stream");
    }

    // A wait that is ready at once leaves a parked wait of another
    // direction on the same socket undisturbed.
    template<class MakePair>
    void checkReadyBesideParked(MakePair make, char const* socket)
    {
        watch_.enter(std::string(socket) + " ready beside parked");
        io_context ioc(Backend);
        auto [s, peer] = make(ioc, false);

        wait_result rd, wr;
        auto ex = ioc.get_executor();
        capy::run_async(ex)(record_wait(s, wait_type::read, rd));
        test::park(ioc);
        BOOST_TEST(!rd.done);

        capy::run_async(ex)(record_wait(s, wait_type::write, wr));
        test::pump_until(ioc, wr.done);
        BOOST_TEST(wr.done && !wr.ec);
        BOOST_TEST(!rd.done);

        apply(event::data, s, peer);
        test::pump_until(ioc, rd.done);
        BOOST_TEST(rd.done && !rd.ec);
        end_pending(ioc, s, rd);
    }

    void testReadyBesideParked()
    {
        checkReadyBesideParked(make_tcp_pair, "tcp");
        checkReadyBesideParked(make_local_pair, "local_stream");
        checkReadyBesideParked(make_udp_pair, "udp");
    }

#if defined(__linux__)
    // A datagram error is consumed by whichever call reads it first, so
    // an error wait parked beside a receive must see it before the
    // receive's own syscall takes it.
    void testDatagramErrorBesideReceive()
    {
        watch_.enter("udp refused beside receive");
        io_context ioc(Backend);
        auto [s, peer] = make_udp_pair(ioc, false);

        bool received = false;
        auto receiver = [&]() -> capy::task<> {
            char buf[8];
            [[maybe_unused]] auto [ec, n] =
                co_await s.recv(capy::mutable_buffer(buf, sizeof(buf)));
            received = true;
        };
        wait_result er;
        capy::run_async(ioc.get_executor())(receiver());
        capy::run_async(ioc.get_executor())(
            record_wait(s, wait_type::error, er));
        test::park(ioc);
        BOOST_TEST(!er.done);

        apply(event::refused, s, peer);
        report(
            verdict(ioc, s, wait_type::error, er, R), "udp",
            "refused beside receive", wait_type::error, true);
        test::pump_until(ioc, received);
        end_pending(ioc, s, er);
        if (!received)
        {
            s.cancel();
            test::pump_until(ioc, received);
        }
    }
#endif

    void run()
    {
        testTcp();
        testNativeTcp();
        testLocalStream();
        testUdp();
        testUnconnected();
        testKindsTogether();
        testReadyBesideParked();
        testFailedConnect();
#if defined(__linux__)
        testDatagramErrorBesideReceive();
#endif
        if (write_cells_skipped_ != 0)
            test_suite::log << "  skipped " << write_cells_skipped_
                            << " write cells: no backpressure\n";
        BOOST_TEST(write_cells_run_ > 0);
    }
};

COROSIO_BACKEND_TESTS(wait_semantics_test, "boost.corosio.wait_semantics")

} // namespace boost::corosio
