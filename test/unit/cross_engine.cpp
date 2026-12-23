//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Cross-backend engine interop: an OpenSSL engine and a WolfSSL
// engine complete handshakes and exchange data through the same
// in-memory byte shuttle, transport-free.

#include <boost/corosio/tls_context.hpp>

#if defined(BOOST_COROSIO_HAS_OPENSSL) && defined(BOOST_COROSIO_HAS_WOLFSSL)

// The engine headers are vendor-free precisely so this TU can
// exist: the real OpenSSL and WolfSSL headers cannot coexist in one
// TU (WolfSSL's OpenSSL-compat layer clashes with genuine OpenSSL
// declarations on some builds).
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/wolfssl_stream.hpp>

#include "src/openssl/src/detail/engine.hpp"
#include "src/wolfssl/src/detail/engine.hpp"

#ifdef OPENSSL_VERSION_NUMBER
#error cross_engine.cpp must stay vendor-header-free
#endif
#ifdef WOLFSSL_VERSION
#error cross_engine.cpp must stay vendor-header-free
#endif

#include "engine_shuttle.hpp"
#include "test_utils.hpp"
#include "test_suite.hpp"

#include <boost/capy/error.hpp>

#include <algorithm>
#include <cstddef>
#include <string>
#include <system_error>
#include <vector>

namespace boost::corosio {

namespace {

using detail::engine_op;

// The two engines spell `init` differently: WolfSSL binds the role at
// session creation (its client/server methods differ), while OpenSSL
// derives it from the first handshake op. These adapters let one
// templated scenario drive either backend.
inline std::error_code
parity_init(detail::openssl::engine& e, tls_context const& c, tls_role)
{
    return e.init(c);
}

inline std::error_code
parity_init(detail::wolfssl::engine& e, tls_context const& c, tls_role role)
{
    return e.init(c, role, std::string());
}

// Observable outcomes of the parity scenario, captured per backend so
// the two can be compared for equality.
struct parity_result
{
    bool handshake_ok           = false;
    bool wrong_ca_rejected      = false;
    bool shutdown_ok            = false;
    bool both_received_shutdown = false;
    std::error_code read_after_close_ec;
    std::size_t read_after_close_n = ~std::size_t{0};
};

// Run the parity scenario through a same-backend engine pair.
template<class Engine>
parity_result
run_parity()
{
    parity_result out;

    // A handshake against a trusted CA succeeds, followed by a clean
    // bidirectional shutdown and a read past the close.
    {
        auto cctx = test::make_client_context();
        auto sctx = test::make_server_context();
        Engine client;
        Engine server;
        BOOST_TEST(!parity_init(client, cctx, tls_role::client));
        BOOST_TEST(!parity_init(server, sctx, tls_role::server));

        out.handshake_ok = test::run_engine_handshake(client, server);
        if (out.handshake_ok)
        {
            out.shutdown_ok = test::run_engine_shutdown(client, server);
            out.both_received_shutdown =
                client.received_shutdown() && server.received_shutdown();

            char buf[64];
            auto const r = client.perform(engine_op::read, buf, sizeof(buf));
            out.read_after_close_ec = r.ec;
            out.read_after_close_n  = r.bytes;
        }
    }

    // A server certificate the client does not trust is rejected, never
    // silently accepted by one backend.
    {
        auto cctx = test::make_wrong_ca_context();
        auto sctx = test::make_server_context();
        Engine client;
        Engine server;
        // The wrong CA is a valid, loadable trust anchor that simply does
        // not sign the server, so init succeeds on both backends and the
        // rejection lands at the handshake (no signer to confirm the
        // server's certificate).
        BOOST_TEST(!parity_init(client, cctx, tls_role::client));
        BOOST_TEST(!parity_init(server, sctx, tls_role::server));
        out.wrong_ca_rejected = !test::run_engine_handshake(client, server);
    }

    return out;
}

} // namespace

struct cross_engine_test
{
    template<class Client, class Server>
    void exchange(Client& client, Server& server)
    {
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string const c2s = "engine interop client to server";
        std::string const s2c = "engine interop server to client";
        std::string got;

        BOOST_TEST(test::engine_send(client, server, c2s));
        BOOST_TEST(test::engine_recv(server, client, got, c2s.size()));
        BOOST_TEST(got == c2s);

        BOOST_TEST(test::engine_send(server, client, s2c));
        BOOST_TEST(test::engine_recv(client, server, got, s2c.size()));
        BOOST_TEST(got == s2c);
    }

    void testOpensslClientWolfsslServer()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        detail::openssl::engine client;
        detail::wolfssl::engine server;
        BOOST_TEST(!client.init(client_ctx));
        BOOST_TEST(!server.init(server_ctx, tls_role::server, std::string()));
        exchange(client, server);
    }

    void testWolfsslClientOpensslServer()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        detail::wolfssl::engine client;
        detail::openssl::engine server;
        BOOST_TEST(!client.init(client_ctx, tls_role::client, std::string()));
        BOOST_TEST(!server.init(server_ctx));
        exchange(client, server);
    }

    /** A WolfSSL client checks a TLS 1.2 staple however the server's
        flight arrives, and never leaves an intermediate trusted.

        Over TLS 1.2, the staple follows the certificates in a message of
        its own, and WolfSSL checks it against the intermediate it
        learned from them. The flight is fed in pieces, its messages
        framed as OpenSSL sent them, together in one record, or split
        into small records; one-byte records also outgrow the input
        staging. In one case, warning alerts come in between. After each
        piece, two more clients use the same context: one completes a
        handshake, and one must reject a server that sends its leaf
        alone.
    */
    void testWolfsslStapleArrivesInPieces()
    {
        if (!openssl_supports_ocsp(tls_role::server) ||
            !wolfssl_supports_ocsp(tls_role::client))
            return;
        auto const good = test::as_bytes(test::ocsp_chain_good_response);
        auto client_ctx =
            test::make_stapling_client_context(tls_version::tls_1_2);
        // The root is there for size: one-byte records of this flight must
        // outgrow the input staging.
        tls_context server_ctx;
        test::require_ok(server_ctx.use_certificate_chain(
            std::string(test::ocsp_chain_leaf_cert_pem) +
            test::intermediate_cert_pem + test::root_ca_cert_pem));
        test::require_ok(server_ctx.use_private_key(
            test::ocsp_chain_leaf_key_pem, tls_file_format::pem));
        test::require_ok(server_ctx.set_ocsp_staple(good));
        tls_context leaf_only;
        test::require_ok(leaf_only.use_certificate(
            test::ocsp_chain_leaf_cert_pem, tls_file_format::pem));
        test::require_ok(leaf_only.use_private_key(
            test::ocsp_chain_leaf_key_pem, tls_file_format::pem));
        test::require_ok(leaf_only.set_ocsp_staple(good));

        auto handshake = [&](tls_context const& ctx) {
            detail::wolfssl::engine client;
            detail::openssl::engine server;
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            BOOST_TEST(!server.init(ctx));
            return test::run_engine_handshake(client, server);
        };

        struct
        {
            std::size_t record_size; // 0 keeps the server's records
            bool warnings;
        } const cases[] = {
            {0, false}, {0, true}, {16384, false}, {100, false}, {1, false}};
        for (auto const& [record_size, warnings] : cases)
        {
            detail::wolfssl::engine client;
            detail::openssl::engine server;
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            BOOST_TEST(!server.init(server_ctx));

            // The ClientHello in, the server's first flight out.
            BOOST_TEST(
                !client.perform(engine_op::handshake_client, nullptr, 0).ec);
            test::shuttle_bytes(client, server);
            BOOST_TEST(
                !server.perform(engine_op::handshake_server, nullptr, 0).ec);
            std::vector<unsigned char> flight;
            unsigned char buf[4096];
            for (std::size_t n; (n = server.get_output(buf, sizeof(buf))) > 0;)
                flight.insert(flight.end(), buf, buf + n);

            if (record_size != 0)
                flight = reframe(flight, record_size);
            // A warning alert before the ServerHello and one after each of
            // the first two records.
            if (warnings)
            {
                std::size_t at = 0;
                for (int i = 0; i < 3; ++i)
                {
                    flight.insert(
                        flight.begin() + std::ptrdiff_t(at),
                        {21, 3, 3, 0, 2, 1, 112}); // unrecognized_name
                    at += 7;
                    at += 5 +
                        (std::size_t{flight[at + 3]} << 8 | flight[at + 4]);
                }
            }
            if (record_size == 1)
                BOOST_TEST(flight.size() > std::size_t{17} * 1024);
            // Twenty pieces, cut anywhere, even inside a record.
            std::size_t const piece = flight.size() / 20 + 1;
            for (std::size_t off = 0; off < flight.size(); off += piece)
            {
                std::size_t const len =
                    (std::min)(piece, flight.size() - off);
                for (std::size_t fed = 0; fed < len;)
                {
                    std::size_t const n =
                        client.put_input(flight.data() + off + fed, len - fed);
                    if (!BOOST_TEST(n > 0))
                        return;
                    fed += n;
                    BOOST_TEST(
                        !client.perform(engine_op::handshake_client, nullptr, 0)
                             .ec);
                }
                BOOST_TEST(!handshake(leaf_only));
                BOOST_TEST(handshake(server_ctx));
                BOOST_TEST(!handshake(leaf_only));
            }
            BOOST_TEST(test::run_engine_handshake(client, server));
        }
    }

    // The handshake messages of `flight` in records of up to `size` bytes.
    // A message's 4-byte header stays in one record: WolfSSL refuses one
    // that is split.
    static std::vector<unsigned char>
    reframe(std::vector<unsigned char> const& flight, std::size_t size)
    {
        std::vector<unsigned char> messages;
        for (std::size_t off = 0; off < flight.size();)
        {
            std::size_t const len =
                std::size_t{flight[off + 3]} << 8 | flight[off + 4];
            BOOST_TEST_EQ(flight[off], 22);
            auto const body = flight.begin() + std::ptrdiff_t(off + 5);
            messages.insert(messages.end(), body, body + std::ptrdiff_t(len));
            off += 5 + len;
        }
        std::vector<unsigned char> out;
        std::size_t next = 0; // the first message that starts at or after off
        for (std::size_t off = 0; off < messages.size();)
        {
            std::size_t end = (std::min)(off + size, messages.size());
            while (next < end)
            {
                if (end - next < 4)
                {
                    end = next == off ? next + 4 : next;
                    if (end == next)
                        break;
                }
                next += 4 +
                    (std::size_t{messages[next + 1]} << 16 |
                     std::size_t{messages[next + 2]} << 8 | messages[next + 3]);
            }
            std::size_t const n = end - off;
            out.insert(
                out.end(),
                {22, 3, 3, static_cast<unsigned char>(n >> 8),
                 static_cast<unsigned char>(n)});
            auto const from = messages.begin() + std::ptrdiff_t(off);
            out.insert(out.end(), from, from + std::ptrdiff_t(n));
            off = end;
        }
        return out;
    }

    /** Every meaningful `map_fill_error` cell, direct.

        A pure function, cheap to exhaust exactly rather than sample
        through the engines that happen to call it.
    */
    void testMapFillErrorTable()
    {
        using detail::engine_op;
        using detail::map_fill_error;

        // shutdown: an empty ec and canceled pass through untouched,
        // ahead of the close-family / received-shutdown logic below.
        BOOST_TEST(!map_fill_error(engine_op::shutdown, {}, false));
        BOOST_TEST(
            map_fill_error(
                engine_op::shutdown, make_error_code(capy::error::canceled),
                true) == capy::error::canceled);

        // shutdown: every close-family member, both received states.
        std::error_code const family[] = {
            make_error_code(capy::error::eof),
            make_error_code(std::errc::connection_reset),
            make_error_code(std::errc::connection_aborted),
            make_error_code(std::errc::broken_pipe)};
        for (auto const& ec : family)
        {
            BOOST_TEST(!map_fill_error(engine_op::shutdown, ec, true));
            BOOST_TEST(
                map_fill_error(engine_op::shutdown, ec, false) ==
                capy::error::stream_truncated);
        }

        // shutdown: outside the family, the received bit must never
        // swallow an unrelated fault.
        BOOST_TEST(
            map_fill_error(
                engine_op::shutdown,
                make_error_code(std::errc::invalid_argument),
                true) == std::errc::invalid_argument);

        // read / write: eof remaps on the received bit; anything else
        // passes through.
        for (auto op : {engine_op::read, engine_op::write})
        {
            BOOST_TEST(
                map_fill_error(op, make_error_code(capy::error::eof), true) ==
                capy::error::eof);
            BOOST_TEST(
                map_fill_error(op, make_error_code(capy::error::eof), false) ==
                capy::error::stream_truncated);
            BOOST_TEST(
                map_fill_error(
                    op, make_error_code(std::errc::connection_reset), true) ==
                std::errc::connection_reset);
        }

        // handshake: every error passes through unchanged, including the
        // exact eof code read/write would otherwise remap.
        for (auto op :
             {engine_op::handshake_client, engine_op::handshake_server})
            for (bool received : {false, true})
                BOOST_TEST(
                    map_fill_error(
                        op, make_error_code(capy::error::eof), received) ==
                    capy::error::eof);
    }

    /** The two backends behave identically on the operations that must
        not diverge.

        The shared stream suite runs the same scenarios against each
        backend but tolerates legitimate library differences via runtime
        branches (a write after our own close_notify: WolfSSL queues it,
        OpenSSL faults). This pins the behaviors that must be the same,
        asserting the WolfSSL and OpenSSL outcomes are equal rather than
        merely individually valid.

        Out of scope by design: write-after-close (documented divergence)
        and raw library error codes (necessarily backend-specific).
        Transport-truncation mapping is covered exhaustively by
        `testMapFillErrorTable`.
    */
    void testBackendParity()
    {
        auto const w = run_parity<detail::wolfssl::engine>();
        auto const o = run_parity<detail::openssl::engine>();

        // Handshake success.
        BOOST_TEST(w.handshake_ok == o.handshake_ok);
        BOOST_TEST(w.handshake_ok);

        // Handshake failure: an untrusted server cert is rejected by both.
        BOOST_TEST(w.wrong_ca_rejected == o.wrong_ca_rejected);
        BOOST_TEST(w.wrong_ca_rejected);

        // Clean bidirectional shutdown completes and latches the peer's
        // close on both.
        BOOST_TEST(w.shutdown_ok == o.shutdown_ok);
        BOOST_TEST(w.shutdown_ok);
        BOOST_TEST(w.both_received_shutdown == o.both_received_shutdown);
        BOOST_TEST(w.both_received_shutdown);

        // A read after the close reports eof with no bytes on both, rather
        // than parking or surfacing a raw library code. This is the parity
        // the minimal-WolfSSL close-state handling must preserve.
        BOOST_TEST(w.read_after_close_ec == o.read_after_close_ec);
        BOOST_TEST(w.read_after_close_ec == capy::error::eof);
        BOOST_TEST_EQ(w.read_after_close_n, o.read_after_close_n);
        BOOST_TEST_EQ(w.read_after_close_n, std::size_t{0});
    }

    void run()
    {
        testOpensslClientWolfsslServer();
        testWolfsslClientOpensslServer();
        testWolfsslStapleArrivesInPieces();
        testMapFillErrorTable();
        testBackendParity();
    }
};

TEST_SUITE(cross_engine_test, "boost.corosio.cross_engine");

} // namespace boost::corosio

#endif
