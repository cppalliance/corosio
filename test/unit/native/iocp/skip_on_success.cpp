//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

// Test that header file is self-contained.
#include <boost/corosio/native/detail/iocp/win_skip_on_success.hpp>

#include <boost/corosio/backend.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/random_access_file.hpp>
#include <boost/corosio/stream_file.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/win_stream_handle.hpp>
#include <boost/corosio/native/detail/iocp/win_dissociate.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>

#include "temp_path.hpp"
#include "win_test_handles.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

namespace {

bool
in_mode(native_handle_type h) noexcept
{
    return detail::has_skip_on_success(reinterpret_cast<HANDLE>(h));
}

io_context_options
with_mode(skip_on_success_mode m, unsigned budget = 16)
{
    io_context_options opts;
    opts.skip_on_success   = m;
    opts.inline_budget_max = budget;
    return opts;
}

constexpr std::string_view payload = "0123456789abcdefghijklmnopqrstuv";

// Reads the payload a byte at a time, so with the bytes already queued
// most reads succeed the moment they are issued.
template<class Stream>
capy::task<>
read_bytewise(Stream& s, std::string& out, std::error_code& ec)
{
    while (out.size() < payload.size())
    {
        char c;
        auto [e, n] = co_await s.read_some(capy::mutable_buffer(&c, 1));
        if (e)
        {
            ec = e;
            co_return;
        }
        out.append(&c, n);
    }
}

template<class Stream>
capy::task<>
write_all(Stream& s, std::error_code& ec)
{
    std::size_t done = 0;
    while (done < payload.size())
    {
        auto [e, n] = co_await s.write_some(
            capy::const_buffer(payload.data() + done, payload.size() - done));
        if (e)
        {
            ec = e;
            co_return;
        }
        done += n;
    }
}

// Writes the payload from one end, then reads it back bytewise from the
// other, once the bytes are queued at the reader.
template<class Stream>
void
round_trip(io_context& ioc, Stream& writer, Stream& reader)
{
    std::error_code wec, rec;
    capy::run_async(ioc.get_executor())(write_all(writer, wec));
    ioc.run();
    ioc.restart();
    BOOST_TEST(!wec);

    std::string got;
    capy::run_async(ioc.get_executor())(read_bytewise(reader, got, rec));
    ioc.run();
    ioc.restart();
    BOOST_TEST(!rec);
    BOOST_TEST(got == payload);
}

capy::task<>
recv_datagrams(
    udp_socket& s, endpoint from, int count, int& good, std::error_code& ec)
{
    for (int i = 0; i < count; ++i)
    {
        char buf[16];
        endpoint src;
        auto [e, n] =
            co_await s.recv_from(capy::mutable_buffer(buf, sizeof(buf)), src);
        if (e)
        {
            ec = e;
            co_return;
        }
        if (n == 1 && buf[0] == static_cast<char>('a' + i) && src == from)
            ++good;
    }
}

capy::task<>
send_datagrams(udp_socket& s, endpoint to, int count, std::error_code& ec)
{
    for (int i = 0; i < count; ++i)
    {
        char const c = static_cast<char>('a' + i);
        auto [e, n]  = co_await s.send_to(capy::const_buffer(&c, 1), to);
        if (e || n != 1)
        {
            ec = e ? e : std::make_error_code(std::errc::io_error);
            co_return;
        }
    }
}

// Receives a waiting datagram into a buffer too small for it, then
// the next one, which must be the second datagram and not a second
// completion of the first.
capy::task<>
recv_truncated_then_next(
    udp_socket& s,
    int& first_done,
    std::error_code& second_ec,
    std::size_t& second_n,
    char (&second_buf)[8])
{
    char small[8];
    endpoint from;
    auto [e1, n1] =
        co_await s.recv_from(capy::mutable_buffer(small, sizeof(small)), from);
    std::ignore = e1;
    std::ignore = n1;
    ++first_done;
    auto [e2, n2] = co_await s.recv_from(
        capy::mutable_buffer(second_buf, sizeof(second_buf)), from);
    second_ec = e2;
    second_n  = n2;
}

capy::task<>
send_big_then_small(udp_socket& s, endpoint to, std::error_code& ec)
{
    char big[64];
    std::memset(big, 'x', sizeof(big));
    auto [e1, n1] =
        co_await s.send_to(capy::const_buffer(big, sizeof(big)), to);
    std::ignore   = n1;
    auto [e2, n2] = co_await s.send_to(capy::const_buffer("ok", 2), to);
    std::ignore   = n2;
    ec            = e1 ? e1 : e2;
}

capy::task<>
read_file_bytewise_at(
    random_access_file& f, std::string& out, std::error_code& ec)
{
    while (out.size() < payload.size())
    {
        char c;
        auto [e, n] =
            co_await f.read_some_at(out.size(), capy::mutable_buffer(&c, 1));
        if (e)
        {
            ec = e;
            co_return;
        }
        out.append(&c, n);
    }
}

capy::task<>
read_once(
    win_stream_handle& h,
    char* buf,
    std::size_t size,
    std::size_t& got,
    std::error_code& ec,
    bool& done)
{
    auto [e, n] = co_await h.read_some(capy::mutable_buffer(buf, size));
    ec          = e;
    got         = n;
    done        = true;
}

// Writes the payload into a pipe the test holds the other end of; the
// write returns once the bytes are in the pipe's buffer.
void
fill_pipe(HANDLE client)
{
    DWORD written = 0;
    BOOST_TEST(
        ::WriteFile(
            client, payload.data(), static_cast<DWORD>(payload.size()),
            &written, nullptr));
    BOOST_TEST(written == payload.size());
}

// Connects, then accepts the connection waiting in the backlog, so the
// accept can succeed when issued.
template<class Acceptor, class Socket, class Endpoint>
void
accept_waiting(
    io_context& ioc, Acceptor& acc, Endpoint ep, Socket& client, Socket& peer)
{
    std::error_code cec, aec;
    capy::run_async(ioc.get_executor())(
        [](Socket& c, Endpoint e, std::error_code& ec) -> capy::task<> {
            auto [r] = co_await c.connect(e);
            ec       = r;
        }(client, ep, cec));
    ioc.run();
    ioc.restart();
    BOOST_TEST(!cec);

    capy::run_async(ioc.get_executor())(
        [](Acceptor& a, Socket& p, std::error_code& ec) -> capy::task<> {
            auto [r] = co_await a.accept(p);
            ec       = r;
        }(acc, peer, aec));
    ioc.run();
    ioc.restart();
    BOOST_TEST(!aec);
    BOOST_TEST(peer.is_open());
}

// Handlers run reading the queued payload bytewise from an adopted pipe.
std::size_t
pipe_read_handlers(io_context_options const& opts, bool set_mode)
{
    io_context ioc(iocp, opts, 1);
    auto p = test::make_pipe_pair();
    if (set_mode)
        BOOST_TEST(detail::enable_skip_on_success(p.server.get()));
    win_stream_handle h(ioc);
    BOOST_TEST(
        !h.assign(reinterpret_cast<native_handle_type>(p.server.release())));
    fill_pipe(p.client.get());

    std::string got;
    std::error_code ec;
    capy::run_async(ioc.get_executor())(read_bytewise(h, got, ec));
    std::size_t const n = ioc.run();
    BOOST_TEST(!ec);
    BOOST_TEST(got == payload);
    return n;
}

// Handlers run reading four queued chunks of `chunk` bytes from an
// adopted pipe, one read per chunk.
std::size_t
pipe_chunk_read_handlers(bool set_mode, std::size_t chunk)
{
    io_context ioc(iocp, io_context_options{}, 1);
    auto p = test::make_pipe_pair(false, static_cast<DWORD>(8 * chunk));
    if (set_mode)
        BOOST_TEST(detail::enable_skip_on_success(p.server.get()));
    win_stream_handle h(ioc);
    BOOST_TEST(
        !h.assign(reinterpret_cast<native_handle_type>(p.server.release())));
    std::string const data(4 * chunk, 'x');
    BOOST_TEST(test::write_all(
        p.client.get(), data.data(), static_cast<DWORD>(data.size())));

    std::size_t short_reads = 0;
    std::error_code ec;
    capy::run_async(ioc.get_executor())(
        [](win_stream_handle& h, std::size_t chunk, std::size_t& short_reads,
           std::error_code& ec) -> capy::task<> {
            std::string buf(chunk, '\0');
            for (int i = 0; i < 4; ++i)
            {
                auto [e, n] = co_await h.read_some(
                    capy::mutable_buffer(buf.data(), buf.size()));
                if (e)
                {
                    ec = e;
                    co_return;
                }
                if (n != chunk)
                    ++short_reads;
            }
        }(h, chunk, short_reads, ec));
    std::size_t const n = ioc.run();
    BOOST_TEST(!ec);
    BOOST_TEST_EQ(short_reads, 0u);
    return n;
}

} // namespace

struct skip_on_success_test
{
    void testSocketHelpers()
    {
        io_context ioc(iocp, with_mode(skip_on_success_mode::disabled), 1);
        tcp_socket s(ioc);
        BOOST_TEST(!s.open());
        auto const sock = static_cast<SOCKET>(s.native_handle());
        BOOST_TEST(!in_mode(s.native_handle()));

        BOOST_TEST(
            detail::socket_allows_skip_on_success(sock, AF_INET, SOCK_STREAM));
        // Asked again, the cached answer agrees.
        BOOST_TEST(
            detail::socket_allows_skip_on_success(sock, AF_INET, SOCK_STREAM));
        BOOST_TEST(!detail::socket_allows_skip_on_success(
            sock, AF_APPLETALK, SOCK_STREAM));

        BOOST_TEST(
            !detail::try_skip_on_success(false, sock, AF_INET, SOCK_STREAM));
        BOOST_TEST(!in_mode(s.native_handle()));
        BOOST_TEST(
            detail::try_skip_on_success(true, sock, AF_INET, SOCK_STREAM));
        BOOST_TEST(in_mode(s.native_handle()));
    }

    void testDefaultContextSetsMode()
    {
        io_context ioc(iocp);

        tcp_socket t(ioc);
        BOOST_TEST(!t.open());
        BOOST_TEST(in_mode(t.native_handle()));

        udp_socket u(ioc);
        BOOST_TEST(!u.open());
        BOOST_TEST(in_mode(u.native_handle()));

        local_stream_socket l(ioc);
        BOOST_TEST(!l.open());
        BOOST_TEST(in_mode(l.native_handle()));

        auto [ec, a, b] = test::make_socket_pair(ioc);
        BOOST_TEST(!ec);
        BOOST_TEST(in_mode(a.native_handle()));
        BOOST_TEST(in_mode(b.native_handle()));

        local_stream_socket la(ioc), lb(ioc);
        BOOST_TEST(!connect_pair(la, lb));
        BOOST_TEST(in_mode(la.native_handle()));
        BOOST_TEST(in_mode(lb.native_handle()));

        // A listener completes no transfer, so it is left alone.
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!in_mode(acc.native_handle()));

        test::temp_file tf("skip_on_success_", "x");
        stream_file sf(ioc);
        BOOST_TEST(!sf.open(tf.path, file_base::read_only));
        BOOST_TEST(in_mode(sf.native_handle()));
        random_access_file rf(ioc);
        BOOST_TEST(!rf.open(tf.path, file_base::read_only));
        BOOST_TEST(in_mode(rf.native_handle()));
    }

    void testOptionChoices()
    {
        auto opened_in_mode = [](io_context_options const& opts,
                                 unsigned hint) {
            io_context ioc(iocp, opts, hint);
            tcp_socket s(ioc);
            BOOST_TEST(!s.open());
            return in_mode(s.native_handle());
        };

        BOOST_TEST(opened_in_mode(io_context_options{}, 1));
        BOOST_TEST(opened_in_mode(with_mode(skip_on_success_mode::enabled), 1));
        BOOST_TEST(
            !opened_in_mode(with_mode(skip_on_success_mode::disabled), 1));

        // With no budget the mode would only cost a re-post.
        BOOST_TEST(
            !opened_in_mode(with_mode(skip_on_success_mode::automatic, 0), 1));
        BOOST_TEST(
            opened_in_mode(with_mode(skip_on_success_mode::enabled, 0), 1));

        // Defaults with several threads post everything.
        BOOST_TEST(!opened_in_mode(io_context_options{}, 4));
        BOOST_TEST(opened_in_mode(with_mode(skip_on_success_mode::enabled), 4));
    }

    void testQueuedBytesArriveInEveryMode()
    {
        io_context_options const configs[] = {
            io_context_options{},
            with_mode(skip_on_success_mode::enabled, 0),
            with_mode(skip_on_success_mode::enabled, 2),
            with_mode(skip_on_success_mode::disabled),
        };
        for (auto const& opts : configs)
        {
            io_context ioc(iocp, opts, 1);

            auto [ec, a, b] = test::make_socket_pair(ioc);
            BOOST_TEST(!ec);
            round_trip(ioc, a, b);

            local_stream_socket la(ioc), lb(ioc);
            BOOST_TEST(!connect_pair(la, lb));
            round_trip(ioc, la, lb);
        }
    }

    void testDatagramSourceOnEveryPath()
    {
        io_context_options const configs[] = {
            io_context_options{},
            with_mode(skip_on_success_mode::enabled, 0),
            with_mode(skip_on_success_mode::enabled, 2),
            with_mode(skip_on_success_mode::disabled),
        };
        for (auto const& opts : configs)
        {
            io_context ioc(iocp, opts, 1);
            udp_socket tx(ioc), rx(ioc);
            BOOST_TEST(!tx.open());
            BOOST_TEST(!rx.open());
            BOOST_TEST(!tx.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!rx.bind(endpoint(ipv4_address::loopback(), 0)));

            constexpr int count = 8;
            std::error_code sec, rec;
            capy::run_async(ioc.get_executor())(
                send_datagrams(tx, rx.local_endpoint(), count, sec));
            ioc.run();
            ioc.restart();
            BOOST_TEST(!sec);

            int good = 0;
            capy::run_async(ioc.get_executor())(
                recv_datagrams(rx, tx.local_endpoint(), count, good, rec));
            ioc.run();
            BOOST_TEST(!rec);
            BOOST_TEST_EQ(good, count);
        }
    }

    void testFilesKeepPositionInEveryMode()
    {
        io_context_options const configs[] = {
            io_context_options{},
            with_mode(skip_on_success_mode::enabled, 0),
            with_mode(skip_on_success_mode::enabled, 2),
            with_mode(skip_on_success_mode::disabled),
        };
        for (auto const& opts : configs)
        {
            io_context ioc(iocp, opts, 1);
            test::temp_file tf("skip_on_success_file_");

            stream_file w(ioc);
            BOOST_TEST(
                !w.open(tf.path, file_base::write_only | file_base::create));
            std::error_code wec;
            capy::run_async(ioc.get_executor())(write_all(w, wec));
            ioc.run();
            ioc.restart();
            BOOST_TEST(!wec);
            w.close();

            // A stream file advances its own offset on each completion.
            stream_file r(ioc);
            BOOST_TEST(!r.open(tf.path, file_base::read_only));
            std::string got;
            std::error_code rec;
            capy::run_async(ioc.get_executor())(read_bytewise(r, got, rec));
            ioc.run();
            ioc.restart();
            BOOST_TEST(!rec);
            BOOST_TEST(got == payload);

            random_access_file ra(ioc);
            BOOST_TEST(!ra.open(tf.path, file_base::read_only));
            std::string got_at;
            capy::run_async(ioc.get_executor())(
                read_file_bytewise_at(ra, got_at, rec));
            ioc.run();
            BOOST_TEST(!rec);
            BOOST_TEST(got_at == payload);
        }
    }

    // A receive into a buffer too small for the waiting datagram fails
    // when issued; it must complete once, in every mode.
    void testTruncatedWaitingDatagramCompletesOnce()
    {
        io_context_options const configs[] = {
            io_context_options{},
            with_mode(skip_on_success_mode::enabled, 0),
            with_mode(skip_on_success_mode::disabled),
        };
        for (auto const& opts : configs)
        {
            io_context ioc(iocp, opts, 1);
            udp_socket tx(ioc), rx(ioc);
            BOOST_TEST(!tx.open());
            BOOST_TEST(!rx.open());
            BOOST_TEST(!tx.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!rx.bind(endpoint(ipv4_address::loopback(), 0)));

            std::error_code sec;
            capy::run_async(ioc.get_executor())(
                send_big_then_small(tx, rx.local_endpoint(), sec));
            ioc.run();
            ioc.restart();
            BOOST_TEST(!sec);

            int first_done = 0;
            std::error_code second_ec;
            std::size_t second_n = 0;
            char second_buf[8]   = {};
            capy::run_async(ioc.get_executor())(recv_truncated_then_next(
                rx, first_done, second_ec, second_n, second_buf));
            ioc.run_for(std::chrono::seconds(10));
            BOOST_TEST_EQ(first_done, 1);
            BOOST_TEST(!second_ec);
            BOOST_TEST_EQ(second_n, 2u);
            BOOST_TEST(std::memcmp(second_buf, "ok", 2) == 0);
            rx.close();
            ioc.restart();
            ioc.run();
        }
    }

    // Detaching a handle from its port also takes it out of the mode,
    // which nothing else can clear.
    void testDetachClearsMode()
    {
        io_context ioc(iocp);
        auto const port = static_cast<HANDLE>(
            ioc.find_service<detail::win_scheduler>()->native_handle());

        SOCKET s = ::WSASocketW(
            AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
        BOOST_TEST(s != INVALID_SOCKET);
        auto const h = reinterpret_cast<HANDLE>(s);
        BOOST_TEST(::CreateIoCompletionPort(h, port, 0, 0) != nullptr);
        BOOST_TEST(detail::enable_skip_on_success(h));
        BOOST_TEST(detail::has_skip_on_success(h));
        BOOST_TEST(detail::dissociate_from_iocp(h));
        BOOST_TEST(!detail::has_skip_on_success(h));
        BOOST_TEST(::closesocket(s) == 0);
    }

    // release() detaches, so what it hands out is out of the mode.
    void testReleaseHandsOutPlainHandles()
    {
        io_context ioc(iocp);

        auto [ec, a, b] = test::make_socket_pair(ioc);
        BOOST_TEST(!ec);
        BOOST_TEST(in_mode(b.native_handle()));
        auto [rel_ec, h] = b.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(!in_mode(h));
        ::closesocket(static_cast<SOCKET>(h));

        test::temp_file tf("skip_on_success_release_", "x");
        stream_file f(ioc);
        BOOST_TEST(!f.open(tf.path, file_base::read_only));
        BOOST_TEST(in_mode(f.native_handle()));
        auto [frel_ec, fh] = f.release();
        BOOST_TEST(!frel_ec);
        BOOST_TEST(!in_mode(fh));
        ::CloseHandle(reinterpret_cast<HANDLE>(fh));
    }

    // The failure the mode causes in code that does not expect it: a
    // read with the bytes already waiting never completes. A socket
    // adopted in the mode must work whatever the context chose.
    void testSocketAdoptedInModeReads()
    {
        io_context src(iocp, with_mode(skip_on_success_mode::disabled), 1);
        auto [ec, a, b] = test::make_socket_pair(src);
        BOOST_TEST(!ec);
        auto [rel_ec, h] = b.release();
        BOOST_TEST(!rel_ec);

        io_context_options const configs[] = {
            io_context_options{},
            with_mode(skip_on_success_mode::disabled),
            with_mode(skip_on_success_mode::automatic, 0),
        };
        for (auto const& opts : configs)
        {
            BOOST_TEST(
                detail::enable_skip_on_success(reinterpret_cast<HANDLE>(h)));
            io_context dst(iocp, opts, 1);
            tcp_socket adopted(dst);
            BOOST_TEST(!adopted.assign(h));
            BOOST_TEST(in_mode(adopted.native_handle()));

            std::error_code wec;
            capy::run_async(src.get_executor())(write_all(a, wec));
            src.run();
            src.restart();
            BOOST_TEST(!wec);

            std::string got;
            std::error_code rec;
            capy::run_async(dst.get_executor())(
                read_bytewise(adopted, got, rec));
            dst.run_for(std::chrono::seconds(10));
            BOOST_TEST(!rec);
            BOOST_TEST(got == payload);

            auto [r2, h2] = adopted.release();
            BOOST_TEST(!r2);
            h = h2;
        }
        ::closesocket(static_cast<SOCKET>(h));
    }

    // A listener adopted in the mode delivers an accept that succeeds
    // when issued through the port.
    void testAdoptedListenerInModeAccepts()
    {
        io_context ioc(iocp);
        {
            tcp_acceptor tmp(ioc);
            BOOST_TEST(!tmp.open());
            BOOST_TEST(!tmp.bind(endpoint(ipv4_address::loopback(), 0)));
            BOOST_TEST(!tmp.listen());
            auto [rel_ec, h] = tmp.release();
            BOOST_TEST(!rel_ec);
            BOOST_TEST(
                detail::enable_skip_on_success(reinterpret_cast<HANDLE>(h)));

            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.assign(h));
            BOOST_TEST(in_mode(acc.native_handle()));
            tcp_socket client(ioc), peer(ioc);
            BOOST_TEST(!client.open());
            accept_waiting(ioc, acc, acc.local_endpoint(), client, peer);
            BOOST_TEST(peer.remote_endpoint() == client.local_endpoint());
            round_trip(ioc, client, peer);
        }
        {
            test::temp_socket_dir tmpdir;
            auto const [ep_ec, ep] = make_local_endpoint(tmpdir.path());
            BOOST_TEST(!ep_ec);
            local_stream_acceptor tmp(ioc);
            BOOST_TEST(!tmp.open());
            BOOST_TEST(!tmp.bind(ep));
            BOOST_TEST(!tmp.listen());
            auto [rel_ec, h] = tmp.release();
            BOOST_TEST(!rel_ec);
            BOOST_TEST(
                detail::enable_skip_on_success(reinterpret_cast<HANDLE>(h)));

            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.assign(h));
            BOOST_TEST(in_mode(acc.native_handle()));
            local_stream_socket client(ioc), peer(ioc);
            BOOST_TEST(!client.open());
            accept_waiting(ioc, acc, ep, client, peer);
            round_trip(ioc, client, peer);
        }
    }

    // A thread that is not running the socket's context has no budget
    // there, so an operation it starts that succeeds at once is queued
    // to the socket's port, and the coroutine resumes on its own context.
    void testOperationsStartedElsewhereAreQueued()
    {
        io_context owner(iocp);
        io_context other(iocp, 1);
        auto [ec, a, b] = test::make_socket_pair(owner);
        BOOST_TEST(!ec);
        BOOST_TEST(in_mode(b.native_handle()));

        std::error_code wec;
        capy::run_async(owner.get_executor())(write_all(a, wec));
        owner.run();
        owner.restart();
        BOOST_TEST(!wec);

        std::string got;
        std::error_code rec;
        capy::run_async(other.get_executor())(read_bytewise(b, got, rec));
        // Alternate the two loops on this thread: each read is started
        // on `other` and delivered through `owner`'s port.
        std::size_t delivered = 0;
        for (int i = 0; i < 1000 && got.size() < payload.size() && !rec; ++i)
        {
            other.poll();
            other.restart();
            delivered += owner.run();
            owner.restart();
        }
        other.run();
        BOOST_TEST(!rec);
        BOOST_TEST(got == payload);
        // One handler on the owner per byte read: none completed inline.
        BOOST_TEST_EQ(delivered, payload.size());
    }

    // Each socket of a pair takes the mode of its own context.
    void testConnectPairFollowsEachContext()
    {
        io_context on(iocp);
        io_context off(iocp, with_mode(skip_on_success_mode::disabled), 1);
        local_stream_socket a(on), b(off);
        BOOST_TEST(!connect_pair(a, b));
        BOOST_TEST(in_mode(a.native_handle()));
        BOOST_TEST(!in_mode(b.native_handle()));
    }

    // Reads that succeed when issued complete without a handler of
    // their own, within the budget.
    void testInlineCompletionSkipsHandlers()
    {
        auto const inline_handlers =
            pipe_read_handlers(io_context_options{}, true);
        auto const queued_handlers =
            pipe_read_handlers(io_context_options{}, false);
        BOOST_TEST_LT(inline_handlers, queued_handlers);

        // Past the budget the results are queued, so a small budget
        // runs more handlers than the default but still fewer than none.
        auto const budget_handlers = pipe_read_handlers(
            with_mode(skip_on_success_mode::automatic, 2), true);
        BOOST_TEST_LE(inline_handlers, budget_handlers);
        BOOST_TEST_LT(budget_handlers, queued_handlers);

        // With no budget every result is queued, mode or not.
        auto const unbudgeted_handlers = pipe_read_handlers(
            with_mode(skip_on_success_mode::enabled, 0), true);
        BOOST_TEST_EQ(unbudgeted_handlers, queued_handlers);
    }

    // Only small transfers complete inline; a larger one is queued so
    // it cannot hold the thread while other connections wait.
    void testLargeTransfersAreQueued()
    {
        constexpr std::size_t limit = detail::win_scheduler::inline_bytes_max;
        BOOST_TEST_LT(
            pipe_chunk_read_handlers(true, limit),
            pipe_chunk_read_handlers(false, limit));
        BOOST_TEST_EQ(
            pipe_chunk_read_handlers(true, limit + 1),
            pipe_chunk_read_handlers(false, limit + 1));
    }

    // A partial read of a message-mode pipe is a warning, not a
    // success, so its packet is still queued in the mode.
    void testPartialMessageInMode()
    {
        io_context ioc(iocp);
        auto p = test::make_pipe_pair(/*message_mode=*/true);
        BOOST_TEST(detail::enable_skip_on_success(p.server.get()));
        win_stream_handle h(ioc);
        BOOST_TEST(!h.assign(
            reinterpret_cast<native_handle_type>(p.server.release())));
        fill_pipe(p.client.get());

        char buf[4];
        std::size_t got = 0;
        std::error_code ec;
        bool done = false;
        capy::run_async(ioc.get_executor())(
            read_once(h, buf, sizeof(buf), got, ec, done));
        ioc.run_for(std::chrono::seconds(10));
        BOOST_TEST(done);
        if (!done)
        {
            // End the parked read while its locals are alive.
            h.close();
            ioc.restart();
            ioc.run();
            return;
        }
        BOOST_TEST(!ec);
        BOOST_TEST_EQ(got, sizeof(buf));
        BOOST_TEST(std::string_view(buf, got) == payload.substr(0, got));
    }

    void run()
    {
        testSocketHelpers();
        testDefaultContextSetsMode();
        testOptionChoices();
        testQueuedBytesArriveInEveryMode();
        testDatagramSourceOnEveryPath();
        testTruncatedWaitingDatagramCompletesOnce();
        testFilesKeepPositionInEveryMode();
        testDetachClearsMode();
        testReleaseHandsOutPlainHandles();
        testSocketAdoptedInModeReads();
        testConnectPairFollowsEachContext();
        testAdoptedListenerInModeAccepts();
        testOperationsStartedElsewhereAreQueued();
        testInlineCompletionSkipsHandlers();
        testLargeTransfersAreQueued();
        testPartialMessageInMode();
    }
};

TEST_SUITE(skip_on_success_test, "boost.corosio.native.iocp.skip_on_success");

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_IOCP
