//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Transport-free unit tests for the WolfSSL record engine: two
// engines shuttle bytes in memory, so every want/ec mapping in
// `perform` is observable directly instead of through a stream.

#include <boost/corosio/tls_context.hpp>

#ifdef BOOST_COROSIO_HAS_WOLFSSL

// wolfssl_category lives with the public stream class
#include <boost/corosio/wolfssl_stream.hpp>

#include "src/wolfssl/src/detail/engine.hpp"

#ifdef BOOST_COROSIO_HAS_OPENSSL
// Vendor-free, so it can join the real WolfSSL headers here.
#include "src/openssl/src/detail/engine.hpp"
#endif

// The engine header is vendor-free; this single-vendor TU pulls in
// the real headers itself for the native-handle tests (key update).
// WolfSSL options must precede every other WolfSSL header so feature
// macros match the linked library.
#include <wolfssl/options.h>
#include <wolfssl/ssl.h>

#include "engine_shuttle.hpp"
#include "test_utils.hpp"
#include "test_suite.hpp"

#include <boost/capy/error.hpp>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <tuple>

namespace boost::corosio {

namespace {

using detail::engine_op;
using detail::engine_want;
using wssl_engine = detail::wolfssl::engine;

// Init both engines from cert contexts; contexts are caller-owned
// because the engines reference the cached native contexts they carry.
bool
init_pair(
    wssl_engine& client,
    wssl_engine& server,
    tls_context const& client_ctx,
    tls_context const& server_ctx)
{
    return !client.init(client_ctx, tls_role::client, std::string()) &&
        !server.init(server_ctx, tls_role::server, std::string());
}

} // namespace

struct wolfssl_engine_test
{
    void testHandshake()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));

        // A fresh server with nothing staged must park on input.
        auto rs = server.perform(engine_op::handshake_server, nullptr, 0);
        BOOST_TEST(!rs.ec);
        BOOST_TEST(rs.want == engine_want::input);

        // The client's first step stages the ClientHello: the want
        // protocol demands the flush before parking on input.
        auto rc = client.perform(engine_op::handshake_client, nullptr, 0);
        BOOST_TEST(!rc.ec);
        BOOST_TEST(rc.want == engine_want::output_then_retry);
        BOOST_TEST(client.pending_output() > 0);

        BOOST_TEST(test::run_engine_handshake(client, server));
        BOOST_TEST(!client.received_shutdown());
        BOOST_TEST(!server.received_shutdown());
    }

    void testAppDataBothDirections()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string const c2s = "hello from the client engine";
        std::string const s2c = "hello from the server engine";
        std::string got;

        BOOST_TEST(test::engine_send(client, server, c2s));
        BOOST_TEST(test::engine_recv(server, client, got, c2s.size()));
        BOOST_TEST(got == c2s);

        BOOST_TEST(test::engine_send(server, client, s2c));
        BOOST_TEST(test::engine_recv(client, server, got, s2c.size()));
        BOOST_TEST(got == s2c);
    }

    void testCloseNotifySequence()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // Shutdown queues our close_notify and waits for the peer's:
        // flush first.
        auto r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(server.pending_output() > 0);
        std::vector<unsigned char> wire(server.pending_output());
        std::size_t const n = server.get_output(wire.data(), wire.size());
        BOOST_TEST_EQ(n, wire.size());

        // Re-queried with empty staging and no fresh input, the
        // shutdown parks on input: WolfSSL reports this state as
        // WANT_READ and the mapping must route it to the same
        // flush-then-fill treatment as SHUTDOWN_NOT_DONE.
        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::input);
        BOOST_TEST_EQ(server.pending_output(), 0u);

        // The peer's read observes the close_notify as a clean eof
        // with a plain done: a received close queues no output.
        BOOST_TEST_EQ(client.put_input(wire.data(), n), n);
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(r.want == engine_want::done);
        BOOST_TEST(r.ec == capy::error::eof);
        BOOST_TEST_EQ(r.bytes, 0u);
        BOOST_TEST(client.received_shutdown());

        // Responding shutdown succeeds immediately (both directions
        // closed) but leaves our close_notify staged: the falsy
        // terminal must still route through the reporting flush.
        r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST(client.received_shutdown());
        BOOST_TEST(client.pending_output() > 0);

        // Write-side close observation is not constructible: WolfSSL
        // permits writes even after a completed local shutdown, so
        // only document the read/shutdown observations here.

        // Deliver the response; the initiator's shutdown completes
        // with success and the received-shutdown bit set.
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);
        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::engine_step_done(r.want));
        BOOST_TEST(server.received_shutdown());
    }

    // Application data that arrives while shutdown waits for the
    // peer's close_notify is discarded by the shutdown; a later read
    // must report that, not a clean end of stream with a hole in it.
    void testShutdownDroppedDataFailsLaterRead()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        auto r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        std::vector<unsigned char> wire(server.pending_output());
        std::ignore = server.get_output(wire.data(), wire.size());

        // The peer had data in flight, then closed.
        std::string data(64, 'x');
        r = client.perform(engine_op::write, data.data(), data.size());
        BOOST_TEST(!r.ec);
        BOOST_TEST_EQ(r.bytes, data.size());
        r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!!r.ec);

        char buf[128];
        r = server.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(!!r.ec);
        BOOST_TEST(r.ec != capy::error::eof);
        BOOST_TEST_EQ(r.bytes, 0u);
    }

    void testShutdownZeroReturnWithPendingOutput()
    {
        // A close_notify consumed by a parked reader surfaces the
        // shutdown re-query as a zero-return fatal, which is a
        // completed close, not an error. With our own close_notify
        // still staged the verdict must be output_then_done so the
        // driver's reporting flush runs.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // Both sides initiate; the client's close_notify stays staged.
        auto r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(client.pending_output() > 0);
        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(test::shuttle_bytes(server, client) > 0);

        // The "parked reader" consumes the peer's close_notify.
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(r.ec == capy::error::eof);
        BOOST_TEST(client.received_shutdown());

        // The shutdown re-query: zero-return fatal, success verdict,
        // staged output still to flush.
        r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST(client.pending_output() > 0);

        // No byte loss: the staged close_notify still completes the
        // peer's shutdown.
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);
        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::engine_step_done(r.want));
        BOOST_TEST(server.received_shutdown());
    }

    void testShutdownBeforeInit()
    {
        // The reachable truthy shutdown terminal: the driver runs
        // shutdown-before-handshake against an engine whose session
        // was never created, and the mapped BAD_FUNC_ARG must come
        // back as a wolfssl-category error.
        wssl_engine eng;
        auto const r = eng.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::done);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == wolfssl_category());
        BOOST_TEST_EQ(eng.pending_output(), 0u);
    }

    void testRekeyUpdateKeys()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // TLS 1.3 rekey: wolfSSL_update_keys stages the KeyUpdate
        // through the engine's send path immediately.
        BOOST_TEST_EQ(wolfSSL_update_keys(server.native_handle()), 1);
        BOOST_TEST(server.pending_output() > 0);
        std::string const msg = "post-rekey payload";
        auto r                = server.perform(
            engine_op::write, const_cast<char*>(msg.data()), msg.size());
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST_EQ(r.bytes, msg.size());
        BOOST_TEST(test::shuttle_bytes(server, client) > 0);

        // A staged, unprocessed KeyUpdate is transparent to the
        // peer's write: rekeying gates reads, not writes.
        char one = 'x';
        r        = client.perform(engine_op::write, &one, 1);
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::engine_step_done(r.want));
        BOOST_TEST_EQ(r.bytes, 1u);

        // The peer's read consumes the KeyUpdate and stages its own
        // KeyUpdate response: output-first demands the flush ride
        // with the data.
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST_EQ(r.bytes, msg.size());
        BOOST_TEST(std::string(buf, r.bytes) == msg);
        BOOST_TEST(client.pending_output() > 0);
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        // The response (and the earlier write) decrypt under the new
        // keys; traffic continues in both directions.
        std::string got;
        BOOST_TEST(test::engine_recv(server, client, got, 1));
        BOOST_TEST(got == "x");
        BOOST_TEST(test::engine_send(server, client, "after"));
        BOOST_TEST(test::engine_recv(client, server, got, 5));
        BOOST_TEST(got == "after");
    }

    // Regression test for issue #439: a TLS 1.3 KeyUpdate processed by a
    // concurrent read while a large write is parked flushing its staging
    // buffer must not cause the writer to re-send already-encrypted plaintext.
    void testKeyUpdateDuringLargeWriteNoDuplication()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        BOOST_TEST(!client_ctx.set_min_protocol_version(tls_version::tls_1_3));
        BOOST_TEST(!server_ctx.set_min_protocol_version(tls_version::tls_1_3));
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::size_t const total = std::size_t{64} * 1024;
        std::string pattern(total, '\0');
        for (std::size_t i = 0; i < total; ++i)
            pattern[i] = static_cast<char>(i % 251);

        std::vector<unsigned char> s2c_wire;
        s2c_wire.reserve(total + 4096);
        std::vector<unsigned char> chunk(8192);
        auto drain_server = [&] {
            for (std::size_t n;
                 (n = server.get_output(chunk.data(), chunk.size())) > 0;)
                s2c_wire.insert(s2c_wire.end(), chunk.data(), chunk.data() + n);
        };

        // First write step: drains staging to simulate flush_output()
        // suspending on socket backpressure.
        std::size_t reported = 0;
        auto r               = server.perform(
            engine_op::write, pattern.data(), pattern.size());
        BOOST_TEST(!r.ec);
        if (test::engine_step_done(r.want))
            reported += r.bytes;
        drain_server();

        // While the writer is parked, the peer requests a TLS 1.3 KeyUpdate
        // and sends a byte; the concurrent reader processes it on the server.
        BOOST_TEST_EQ(wolfSSL_update_keys(client.native_handle()), 1);
        char ping = 'k';
        auto cr   = client.perform(engine_op::write, &ping, 1);
        BOOST_TEST(!cr.ec);
        BOOST_TEST(test::engine_step_done(cr.want));
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        char got_ping = 0;
        auto rr       = server.perform(engine_op::read, &got_ping, 1);
        BOOST_TEST(!rr.ec);
        BOOST_TEST(test::engine_step_done(rr.want));
        BOOST_TEST_EQ(rr.bytes, 1u);
        BOOST_TEST_EQ(got_ping, 'k');
        drain_server();

        // Writer resumes and finishes writing the remaining pattern.
        for (int i = 0; i < 64 && reported < total; ++i)
        {
            r = server.perform(
                engine_op::write, pattern.data() + reported, total - reported);
            BOOST_TEST(!r.ec);
            drain_server();
            if (test::engine_step_done(r.want))
                reported += r.bytes;
        }
        BOOST_TEST_EQ(reported, total);

        // Deliver all server ciphertext to the client and verify the
        // decrypted byte stream matches pattern with no duplicated bytes.
        std::string received;
        received.reserve(total + 4096);
        std::size_t fed = 0;
        char rbuf[8192];
        for (int i = 0; i < 256; ++i)
        {
            if (fed < s2c_wire.size())
                fed += client.put_input(
                    s2c_wire.data() + fed, s2c_wire.size() - fed);
            auto rd = client.perform(engine_op::read, rbuf, sizeof(rbuf));
            BOOST_TEST(!rd.ec);
            if (test::engine_step_done(rd.want))
            {
                received.append(rbuf, rd.bytes);
            }
            else if (rd.want == engine_want::input && fed == s2c_wire.size())
            {
                break;
            }
        }
        BOOST_TEST_EQ(fed, s2c_wire.size());
        BOOST_TEST_EQ(received.size(), pattern.size());
        BOOST_TEST(received == pattern);
    }

    // Same KeyUpdate race when a single-record write starts with the output
    // staging buffer already partially occupied.
    void testKeyUpdateDuringPartiallyOccupiedStagingWriteNoDuplication()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        BOOST_TEST(!client_ctx.set_min_protocol_version(tls_version::tls_1_3));
        BOOST_TEST(!server_ctx.set_min_protocol_version(tls_version::tls_1_3));
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string prefix(5000, 'P');
        std::string pattern(16384, '\0');
        for (std::size_t i = 0; i < pattern.size(); ++i)
            pattern[i] = static_cast<char>(i % 251);
        std::string const expected = prefix + pattern;

        std::vector<unsigned char> s2c_wire;
        s2c_wire.reserve(expected.size() + 4096);
        std::vector<unsigned char> chunk(8192);
        auto drain_server = [&] {
            for (std::size_t n;
                 (n = server.get_output(chunk.data(), chunk.size())) > 0;)
                s2c_wire.insert(s2c_wire.end(), chunk.data(), chunk.data() + n);
        };

        // Leave prefix staged in out_ without draining first.
        auto r0 = server.perform(
            engine_op::write, prefix.data(), prefix.size());
        BOOST_TEST(!r0.ec);
        BOOST_TEST(test::engine_step_done(r0.want));
        BOOST_TEST_EQ(r0.bytes, prefix.size());
        BOOST_TEST(server.pending_output() > 0);

        // Now write a 16 KiB record that exceeds the remaining staging space.
        std::size_t reported = 0;
        auto r               = server.perform(
            engine_op::write, pattern.data(), pattern.size());
        BOOST_TEST(!r.ec);
        if (test::engine_step_done(r.want))
            reported += r.bytes;
        drain_server();

        // Peer sends a TLS 1.3 KeyUpdate while the writer is paused.
        BOOST_TEST_EQ(wolfSSL_update_keys(client.native_handle()), 1);
        char ping = 'k';
        auto cr   = client.perform(engine_op::write, &ping, 1);
        BOOST_TEST(!cr.ec);
        BOOST_TEST(test::engine_step_done(cr.want));
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        char got_ping = 0;
        auto rr       = server.perform(engine_op::read, &got_ping, 1);
        BOOST_TEST(!rr.ec);
        BOOST_TEST(test::engine_step_done(rr.want));
        BOOST_TEST_EQ(rr.bytes, 1u);
        BOOST_TEST_EQ(got_ping, 'k');
        drain_server();

        // Finish writing pattern.
        for (int i = 0; i < 64 && reported < pattern.size(); ++i)
        {
            r = server.perform(
                engine_op::write, pattern.data() + reported,
                pattern.size() - reported);
            BOOST_TEST(!r.ec);
            drain_server();
            if (test::engine_step_done(r.want))
                reported += r.bytes;
        }
        BOOST_TEST_EQ(reported, pattern.size());

        std::string received;
        received.reserve(expected.size() + 4096);
        std::size_t fed = 0;
        char rbuf[8192];
        for (int i = 0; i < 256; ++i)
        {
            if (fed < s2c_wire.size())
                fed += client.put_input(
                    s2c_wire.data() + fed, s2c_wire.size() - fed);
            auto rd = client.perform(engine_op::read, rbuf, sizeof(rbuf));
            BOOST_TEST(!rd.ec);
            if (test::engine_step_done(rd.want))
            {
                received.append(rbuf, rd.bytes);
            }
            else if (rd.want == engine_want::input && fed == s2c_wire.size())
            {
                break;
            }
        }
        BOOST_TEST_EQ(fed, s2c_wire.size());
        BOOST_TEST_EQ(received.size(), expected.size());
        BOOST_TEST(received == expected);
    }

    void testTruncatedRecordWaitsForInput()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string const msg = "cut mid-record";
        auto r                = server.perform(
            engine_op::write, const_cast<char*>(msg.data()), msg.size());
        BOOST_TEST(test::engine_step_done(r.want));
        std::vector<unsigned char> wire(server.pending_output());
        BOOST_TEST_EQ(server.get_output(wire.data(), wire.size()), wire.size());

        // Deliver all but the record tail: the read must park on
        // input, not fail. The truncation error itself is transport
        // policy (`map_fill_error`), decided when eof arrives
        // without a close_notify.
        std::size_t const cut = wire.size() - 5;
        BOOST_TEST_EQ(client.put_input(wire.data(), cut), cut);
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::input);
        BOOST_TEST(!client.received_shutdown());
        BOOST_TEST(
            detail::map_fill_error(
                engine_op::read, make_error_code(capy::error::eof),
                client.received_shutdown()) == capy::error::stream_truncated);

        // The tail completes the record with no byte loss.
        BOOST_TEST_EQ(client.put_input(wire.data() + cut, 5), 5u);
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::engine_step_done(r.want));
        BOOST_TEST(std::string(buf, r.bytes) == msg);
    }

    void testCorruptRecordMapsError()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string const msg = "tamper target";
        auto r                = server.perform(
            engine_op::write, const_cast<char*>(msg.data()), msg.size());
        BOOST_TEST(test::engine_step_done(r.want));
        std::vector<unsigned char> wire(server.pending_output());
        BOOST_TEST_EQ(server.get_output(wire.data(), wire.size()), wire.size());

        wire.back() ^= 0x5a;
        BOOST_TEST_EQ(client.put_input(wire.data(), wire.size()), wire.size());
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        // The failed decrypt queues a fatal alert, so the truthy
        // terminal carries pending output for the best-effort flush.
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST(client.pending_output() > 0);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == wolfssl_category());
        BOOST_TEST_EQ(r.bytes, 0u);
    }

    /** What a client can resume depends on the WolfSSL build and version.

        The stream tests accept a full handshake from any WolfSSL; this
        test knows what to expect. The server keeps no session cache, so
        resuming takes a ticket, also over TLS 1.2.
    */
    void testSessionResumption()
    {
        for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
        {
#if defined(HAVE_SESSION_TICKET)
            bool const resumes = v == tls_version::tls_1_3 ||
                wolfSSL_lib_version_hex() >= 0x05009006;
#else
            bool const resumes = false;
#endif
            auto client_ctx = test::make_client_context();
            auto server_ctx = test::make_server_context();
            test::require_ok(client_ctx.set_max_protocol_version(v));

            wssl_engine client;
            wssl_engine server;
            std::shared_ptr<void> saved;
            for (bool first : {true, false, false})
            {
                client.reset();
                server.reset();
                BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
                if (saved)
                    client.offer_session(saved.get());
                BOOST_TEST(test::run_engine_handshake(client, server));
                BOOST_TEST_EQ(client.session_reused(), resumes && !first);
                BOOST_TEST_EQ(server.session_reused(), resumes && !first);

                // Over TLS 1.3, a session needs a ticket that the client read
                // from this connection, whether or not the handshake resumed.
                if (v == tls_version::tls_1_3)
                    BOOST_TEST(!client.save_session());
                std::string got;
                BOOST_TEST(test::engine_send(server, client, "x"));
                BOOST_TEST(test::engine_recv(client, server, got, 1));
                saved = client.save_session();
#if !defined(OPENSSL_EXTRA)
                // This build cannot tell that a TLS 1.2 session has no ID.
                if (v == tls_version::tls_1_2)
                    continue;
#endif
                BOOST_TEST_EQ(saved != nullptr, resumes);
            }
        }
#if defined(HAVE_SESSION_TICKET)
        BOOST_TEST(wolfssl_supports_session_resumption());
#else
        BOOST_TEST_EQ(
            wolfssl_supports_session_resumption(),
            wolfSSL_lib_version_hex() >= 0x05008000);
#endif
    }

#if defined(BOOST_COROSIO_HAS_OPENSSL) && defined(OPENSSL_EXTRA)
    /** The server decides whether a TLS 1.2 session is too old to resume.

        WolfSSL has a limit of its own, 500 seconds by default. Before 5.9.6,
        a handshake can fail if the server resumes a session past that limit.
    */
    void testOldSession()
    {
        if (!wolfssl_supports_session_resumption())
            return;
        auto const client_ctx = test::make_client_context();
        auto server_ctx       = test::make_server_context();
        test::require_ok(
            server_ctx.set_max_protocol_version(tls_version::tls_1_2));
        std::shared_ptr<void> saved;
        for (bool const resumes : {false, true})
        {
            wssl_engine client;
            detail::openssl::engine server;
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            BOOST_TEST(!server.init(server_ctx));
            if (saved)
                client.offer_session(saved.get());
            BOOST_TEST(test::run_engine_handshake(client, server));
            BOOST_TEST_EQ(client.session_reused(), resumes);

            // OpenSSL forgets a session that does not end with a shutdown.
            BOOST_TEST(test::run_engine_shutdown(client, server));
            saved = client.save_session();

            // The next connection finds it an hour older.
            auto* const session = static_cast<WOLFSSL_SESSION*>(saved.get());
            std::ignore         = wolfSSL_SESSION_set_time(
                session, wolfSSL_SESSION_get_time(session) - 3600);
        }
    }

#if defined(HAVE_SESSION_TICKET)
    /** Offering an expired session leaves none to resume over TLS 1.2.

        WolfSSL does not offer it, but puts parts of it into the new one. A
        handshake that offers the mix can fail.
    */
    void testExpiredSession()
    {
        auto const client_ctx = test::make_client_context();
        auto const tls13_ctx  = test::make_server_context();
        auto tls12_ctx        = test::make_server_context();
        test::require_ok(
            tls12_ctx.set_max_protocol_version(tls_version::tls_1_2));
        wssl_engine client;
        auto connect = [&](tls_context const& server_ctx, void* offered) {
            detail::openssl::engine server;
            client.reset();
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            BOOST_TEST(!server.init(server_ctx));
            if (offered)
                client.offer_session(offered);
            bool const connected = test::run_engine_handshake(client, server);
            // Before 5.9.2, it can fail because the TLS version changed.
            BOOST_TEST(
                connected ||
                (offered && wolfSSL_lib_version_hex() < 0x05009002));
            if (connected)
                BOOST_TEST(test::run_engine_shutdown(client, server));
            return client.save_session();
        };

        auto const saved = connect(tls13_ctx, nullptr);
        BOOST_TEST(saved);
        std::ignore = wolfSSL_SESSION_set_time(
            static_cast<WOLFSSL_SESSION*>(saved.get()), 0);
        BOOST_TEST(!connect(tls12_ctx, saved.get()));
        BOOST_TEST(connect(tls12_ctx, nullptr));
    }
#endif
#endif

    /** A connection that failed leaves no session to resume.

        RFC 5246 section 7.2.2 has a client forget it.
    */
    void testFailedConnectionHasNoSession()
    {
        for (auto op : {engine_op::read, engine_op::shutdown})
        {
            // Before 5.9.6, wolfSSL_shutdown does not report a bad record.
            if (op == engine_op::shutdown &&
                wolfSSL_lib_version_hex() < 0x05009006)
                continue;
            auto client_ctx = test::make_client_context();
            auto server_ctx = test::make_server_context();
            wssl_engine client;
            wssl_engine server;
            BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
            BOOST_TEST(test::run_engine_handshake(client, server));
            std::string got;
            BOOST_TEST(test::engine_send(server, client, "x"));
            BOOST_TEST(test::engine_recv(client, server, got, 1));
#if defined(HAVE_SESSION_TICKET)
            BOOST_TEST(client.save_session());
#endif

            char buf[64] = {};
            BOOST_TEST(!server.perform(engine_op::write, buf, sizeof(buf)).ec);
            std::vector<unsigned char> wire(server.pending_output());
            BOOST_TEST_EQ(
                server.get_output(wire.data(), wire.size()), wire.size());
            wire.back() ^= 0x5a;
            if (op == engine_op::shutdown)
                BOOST_TEST(!client.perform(op, nullptr, 0).ec);
            BOOST_TEST_EQ(
                client.put_input(wire.data(), wire.size()), wire.size());
            BOOST_TEST(client.perform(op, buf, sizeof(buf)).ec);
            BOOST_TEST(!client.save_session());
        }
    }

    void testPartialPutInputNoLoss()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // Two max-size records exceed the input staging capacity.
        std::string msg(std::size_t{2} * 16384, '\0');
        for (std::size_t i = 0; i < msg.size(); ++i)
            msg[i] = static_cast<char>('a' + i % 23);

        std::vector<unsigned char> wire;
        // Heap-backed drain chunk: ASan's pointer-pair checker cannot
        // prove same-object for a stack array's one-past-end pointer,
        // which the range insert below computes a distance from.
        // Reserving the ciphertext upper bound avoids reallocation,
        // whose element move can also trip the checker via
        // optimizer-introduced cross-buffer alias checks.
        wire.reserve(msg.size() + 1024);
        std::vector<unsigned char> chunk(8192);
        std::size_t total = 0;
        for (int i = 0; i < 64 && total < msg.size(); ++i)
        {
            auto r = server.perform(
                engine_op::write, msg.data() + total, msg.size() - total);
            BOOST_TEST(!r.ec);
            for (std::size_t n;
                 (n = server.get_output(chunk.data(), chunk.size())) > 0;)
                wire.insert(wire.end(), chunk.data(), chunk.data() + n);
            if (test::engine_step_done(r.want))
                total += r.bytes;
        }
        BOOST_TEST_EQ(total, msg.size());

        // A single oversized offer fills the staging: the engine
        // accepts what fits and the caller keeps the tail.
        std::size_t fed = client.put_input(wire.data(), wire.size());
        BOOST_TEST(fed > 0);
        BOOST_TEST(fed < wire.size());

        std::string got;
        char buf[8192];
        for (int i = 0; i < 64 && got.size() < msg.size(); ++i)
        {
            auto r = client.perform(engine_op::read, buf, sizeof(buf));
            BOOST_TEST(!r.ec);
            if (test::engine_step_done(r.want))
            {
                got.append(buf, r.bytes);
            }
            else if (r.want == engine_want::input)
            {
                BOOST_TEST(fed < wire.size());
                std::size_t const put =
                    client.put_input(wire.data() + fed, wire.size() - fed);
                BOOST_TEST(put > 0);
                fed += put;
            }
        }
        // Every offered byte arrived, in order, exactly once.
        BOOST_TEST(got == msg);
        BOOST_TEST_EQ(fed, wire.size());
    }

    void testWriteImplicitHandshakeNeedsRead()
    {
        // WolfSSL has no renegotiation analog (the OpenSSL suite's
        // testRekeyWriteNeedsRead pins write-needs-input via TLS 1.2
        // renegotiation instead), but the same driver cell is reachable
        // directly here: wolfSSL_write implicitly drives an unfinished
        // handshake, and the first flight it stages must be flushed
        // before the wait for the peer's answer parks on input.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));

        char one = 'x';
        auto r   = client.perform(engine_op::write, &one, 1);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(client.pending_output() > 0);
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        // Flushed and retried with nothing staged and no answer yet:
        // the write must park on input.
        r = client.perform(engine_op::write, &one, 1);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::input);
        BOOST_TEST_EQ(client.pending_output(), 0u);

        // Drive the implicit handshake to completion, then the write.
        bool wrote = false;
        for (int i = 0; i < 16 && !wrote; ++i)
        {
            auto rs = server.perform(engine_op::handshake_server, nullptr, 0);
            BOOST_TEST(!rs.ec);
            test::shuttle_bytes(server, client);
            r = client.perform(engine_op::write, &one, 1);
            BOOST_TEST(!r.ec);
            test::shuttle_bytes(client, server);
            if (test::engine_step_done(r.want))
            {
                BOOST_TEST_EQ(r.bytes, 1u);
                wrote = true;
            }
        }
        BOOST_TEST(wrote);
        std::string got;
        BOOST_TEST(test::engine_recv(server, client, got, 1));
        BOOST_TEST(got == "x");
    }

    void testShutdownWantWrite()
    {
        // The raw WANT_WRITE branch, distinct from SHUTDOWN_NOT_DONE's
        // "sent, awaiting the peer's" state: filling the outbound
        // staging first means our own close_notify can't even be
        // queued, so the I/O callback itself reports WANT_WRITE.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::vector<char> chunk(4096, 'x');
        std::size_t const staging_size = std::size_t{17} * 1024;
        for (int i = 0; i < 16 && client.pending_output() < staging_size; ++i)
            client.perform(engine_op::write, chunk.data(), chunk.size());
        std::size_t const filled = client.pending_output();
        BOOST_TEST(filled > 0);

        auto const r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        // Nothing new fit: the close_notify itself couldn't be queued.
        BOOST_TEST_EQ(client.pending_output(), filled);
    }

    void testShutdownWantWriteAfterPeerCloseNotify()
    {
        // Peer sends close_notify first, latching received_shutdown(),
        // while our outbound staging is full so wolfSSL_shutdown cannot
        // queue our close_notify and reports WANT_WRITE. perform() must
        // return output_then_retry rather than reporting early success.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // Peer sends close_notify first.
        auto sr = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!sr.ec);
        BOOST_TEST(test::shuttle_bytes(server, client) > 0);

        char rbuf[16]{};
        auto cr = client.perform(engine_op::read, rbuf, sizeof(rbuf));
        BOOST_TEST(cr.ec == capy::error::eof);
        BOOST_TEST(client.received_shutdown());

        // Fill client's outbound staging so our close_notify cannot fit.
        std::vector<char> chunk(4096, 'x');
        std::size_t const staging_size = std::size_t{17} * 1024;
        for (int i = 0; i < 16 && client.pending_output() < staging_size; ++i)
            client.perform(engine_op::write, chunk.data(), chunk.size());
        std::size_t const filled = client.pending_output();
        BOOST_TEST(filled > 0);

        auto const r1 = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r1.ec);
        BOOST_TEST(r1.want == engine_want::output_then_retry);
        BOOST_TEST_EQ(client.pending_output(), filled);

        // Drain staging so client can queue and send its close_notify.
        std::vector<unsigned char> discard(staging_size);
        while (client.get_output(discard.data(), discard.size()) > 0)
        {
        }

        auto const r2 = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r2.ec);
        BOOST_TEST(test::engine_step_done(r2.want));
    }

    // Hostnames longer than 255 bytes must be rejected instead of
    // truncating to unsigned short in wolfSSL_UseSNI.
    void testOversizedHostnameRejected()
    {
        auto client_ctx = test::make_client_context();
        wssl_engine client;
        std::string const huge_host(65537, 'a');
        auto ec = client.init(client_ctx, tls_role::client, huge_host);
        BOOST_TEST(ec == std::errc::invalid_argument);
    }

    void testShutdownZeroReturnNoOutput()
    {
        // Same zero-return-fatal completion as
        // testShutdownZeroReturnWithPendingOutput, but with our own
        // close_notify already drained: the verdict must be the plain
        // `done` shape, not the reporting-flush shape a still-staged
        // tail requires.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        auto r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        // Draining to the peer also drains the client's own tail to zero.
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);
        BOOST_TEST_EQ(client.pending_output(), 0u);

        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(test::shuttle_bytes(server, client) > 0);

        // The "parked reader" consumes the peer's close_notify.
        char buf[64];
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(r.ec == capy::error::eof);
        BOOST_TEST(client.received_shutdown());

        // Requery: zero-return fatal with nothing staged -> plain done.
        r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::done);
        BOOST_TEST_EQ(client.pending_output(), 0u);
    }

    void testHandshakeFatalGarbageInput()
    {
        // A handshake fed non-TLS bytes hits a fatal decode error,
        // mirroring the OpenSSL suite's twin cell; as there, whether an
        // alert gets queued before the library gives up is a version-
        // dependent parse-state detail, so only the want/pending_output()
        // contract is portable, not one specific want.
        auto server_ctx = test::make_server_context();
        wssl_engine server;
        BOOST_TEST(!server.init(server_ctx, tls_role::server, std::string()));

        unsigned char garbage[64];
        for (std::size_t i = 0; i < sizeof(garbage); ++i)
            garbage[i] = static_cast<unsigned char>(i * 37 + 11);
        BOOST_TEST_EQ(
            server.put_input(garbage, sizeof(garbage)), sizeof(garbage));

        auto const r = server.perform(engine_op::handshake_server, nullptr, 0);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == wolfssl_category());
        BOOST_TEST_EQ(r.bytes, 0u);
        if (server.pending_output() > 0)
            BOOST_TEST(r.want == engine_want::output_then_done);
        else
            BOOST_TEST(r.want == engine_want::done);
    }

    void run()
    {
        testConcurrentContextInit();
        testHandshake();
        testAppDataBothDirections();
        testShutdownDroppedDataFailsLaterRead();
        testCloseNotifySequence();
        testShutdownZeroReturnWithPendingOutput();
        testShutdownBeforeInit();
        testRekeyUpdateKeys();
        testKeyUpdateDuringLargeWriteNoDuplication();
        testKeyUpdateDuringPartiallyOccupiedStagingWriteNoDuplication();
        testTruncatedRecordWaitsForInput();
        testCorruptRecordMapsError();
        testSessionResumption();
#if defined(BOOST_COROSIO_HAS_OPENSSL) && defined(OPENSSL_EXTRA)
        testOldSession();
#if defined(HAVE_SESSION_TICKET)
        testExpiredSession();
#endif
#endif
        testFailedConnectionHasNoSession();
        testPartialPutInputNoLoss();
        testWriteImplicitHandshakeNeedsRead();
        testShutdownWantWrite();
        testShutdownWantWriteAfterPeerCloseNotify();
        testOversizedHostnameRejected();
        testShutdownZeroReturnNoOutput();
        testHandshakeFatalGarbageInput();
        testGarbageDerCertificateFailsSetup();
        testGarbageCertificateChainFailsSetup();
        testMismatchedCertAndKeyFailsSetup();
        testInvertedVersionWindowFailsSetup();
        testGarbagePrivateKeyFailsSetup();
        testGarbageCaFailsSetup();
        testNonPemCaFailsSetup();
        testEmptyCaFailsSetup();
        testCorruptCaInBundleSkipped();
        testGarbagePkcs12FailsSetup();
        testGarbageCrlFailsSetup();
        testInvalidCipherListFailsSetup();
        testInvalidTls13CiphersuitesFailsSetup();
        testNoCrossContextSessionResumption();
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
        testVerifyCallbackWithoutExData();
        testVerifyCallbackFailClosedWhenContextMissing();
#endif
    }

    // A certificate that does not parse in the declared format must
    // fail context setup instead of handshaking without an identity.
    void testGarbageDerCertificateFailsSetup()
    {
        tls_context ctx;
        // Whether the garbage surfaces here or at init() is
        // backend-dependent; the init failure below is what matters.
        std::ignore =
            ctx.use_certificate("\x30\x82\x00\x00", tls_file_format::der);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);

        wssl_engine eng;
        // Unlike the OpenSSL engine, wolfSSL surfaces setup_error_
        // directly from init (its check_context() is a no-op).
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // An inverted protocol-version window (min > max) admits no version
    // and must fail context setup closed.
    void testInvertedVersionWindowFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.set_min_protocol_version(tls_version::tls_1_3);
        std::ignore = ctx.set_max_protocol_version(tls_version::tls_1_2);

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // A private key that does not parse must fail setup.
    void testGarbagePrivateKeyFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore = ctx.use_private_key(
            "-----BEGIN PRIVATE KEY-----\nnope\n-----END PRIVATE KEY-----\n",
            tls_file_format::pem);

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // A trust anchor that does not parse must fail setup.
    void testGarbageCaFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.add_certificate_authority(
            "-----BEGIN CERTIFICATE-----\nnope\n-----END CERTIFICATE-----\n");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::client, std::string()));
    }

    // A trust anchor with no PEM block at all must fail setup.
    void testNonPemCaFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority("not a certificate");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::client, std::string()));
    }

    // An empty trust anchor must fail setup.
    void testEmptyCaFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority("");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::client, std::string()));
    }

    // Unlike OpenSSL, a corrupt certificate after a valid one is skipped:
    // a bundle fails only when none of its certificates load.
    void testCorruptCaInBundleSkipped()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority(
            std::string(test::ca_cert_pem) +
            "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");

        wssl_engine eng;
        BOOST_TEST(!eng.init(ctx, tls_role::client, std::string()));
    }

    // A PKCS#12 bundle that does not decode must fail setup closed.
    void testGarbagePkcs12FailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.use_pkcs12("not-a-pkcs12-bundle", "password");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // A CRL that does not parse must fail setup when revocation checking
    // is enabled.
    void testGarbageCrlFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        ctx.set_revocation_policy(tls_revocation_policy::hard_fail);
        std::ignore = ctx.add_crl(
            "-----BEGIN X509 CRL-----\nnope\n-----END X509 CRL-----\n");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::client, std::string()));
    }

    // A cipher list wolfSSL rejects must fail setup.
    void testInvalidCipherListFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.set_ciphersuites("this-is-not-a-cipher");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // Concurrent lazy initialization of distinct tls_context instances
    // must not race on the global verify ex_data index, and every
    // context must still invoke its verify callback.
    void testConcurrentContextInit()
    {
        // Pre-initialize WolfSSL so worker threads do not serialize on
        // one-time library init before reaching verify_cd_ex_index.
        wolfSSL_Init();

        constexpr int num_threads = 8;
        std::atomic<int> ready{0};

        std::atomic<int> init_ok{0};
        std::atomic<int> handshake_ok{0};
        std::atomic<int> verify_called{0};

        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (int i = 0; i < num_threads; ++i)
        {
            threads.emplace_back([&] {
                auto client_ctx = test::make_client_context();
                auto server_ctx = test::make_server_context();
                std::atomic<bool> this_verify{false};
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
                client_ctx.set_verify_callback(
                    [&this_verify](bool preverified, verify_context&) -> bool {
                        this_verify.store(true, std::memory_order_relaxed);
                        return preverified;
                    });
#endif

                ready.fetch_add(1, std::memory_order_relaxed);
                while (ready.load(std::memory_order_relaxed) < num_threads)
                    std::this_thread::yield();

                wssl_engine client;
                wssl_engine server;
                if (init_pair(client, server, client_ctx, server_ctx))
                {
                    init_ok.fetch_add(1, std::memory_order_relaxed);
                    if (test::run_engine_handshake(client, server))
                        handshake_ok.fetch_add(1, std::memory_order_relaxed);
                }
                if (this_verify.load(std::memory_order_relaxed))
                    verify_called.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& t : threads)
            t.join();

        BOOST_TEST_EQ(init_ok.load(), num_threads);
        BOOST_TEST_EQ(handshake_ok.load(), num_threads);
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
        BOOST_TEST_EQ(verify_called.load(), num_threads);
#endif
    }

    // A TLS 1.3 ciphersuite string wolfSSL rejects must fail setup.
    void testInvalidTls13CiphersuitesFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.set_ciphersuites_tls13("TLS_NOT_A_REAL_SUITE");

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // A certificate chain that fails to parse must fail setup.
    void testGarbageCertificateChainFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.use_certificate_chain("not a certificate");
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);

        wssl_engine eng;
        BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
    }

    // A certificate and private key that do not match must fail setup.
    void testMismatchedCertAndKeyFailsSetup()
    {
        {
            tls_context ctx;
            std::ignore = ctx.use_certificate(
                test::server_cert_pem, tls_file_format::pem);
            std::ignore = ctx.use_private_key(
                test::client_key_pem, tls_file_format::pem);

            wssl_engine eng;
            BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
        }
        {
            tls_context ctx;
            std::ignore = ctx.use_certificate_chain(test::server_fullchain_pem);
            std::ignore = ctx.use_private_key(
                test::server_key_pem, tls_file_format::pem);

            wssl_engine eng;
            BOOST_TEST(!!eng.init(ctx, tls_role::server, std::string()));
        }
    }

    // A TLS 1.2 session established with one server tls_context must not
    // resume against a different server tls_context in the same process
    // (otherwise a client without a certificate can bypass require_peer).
    void testNoCrossContextSessionResumption()
    {
        auto client_ctx = test::make_client_context();
        std::ignore =
            client_ctx.set_min_protocol_version(tls_version::tls_1_2);
        std::ignore =
            client_ctx.set_max_protocol_version(tls_version::tls_1_2);

        // Context A: does not verify client certificates.
        auto server_ctx_a = test::make_server_context();
        std::ignore =
            server_ctx_a.set_min_protocol_version(tls_version::tls_1_2);
        std::ignore =
            server_ctx_a.set_max_protocol_version(tls_version::tls_1_2);

        // Context B: requires a client certificate signed by the CA.
        auto server_ctx_b = test::make_server_context();
        std::ignore =
            server_ctx_b.add_certificate_authority(test::ca_cert_pem);
        std::ignore =
            server_ctx_b.set_verify_mode(tls_verify_mode::require_peer);
        std::ignore =
            server_ctx_b.set_min_protocol_version(tls_version::tls_1_2);
        std::ignore =
            server_ctx_b.set_max_protocol_version(tls_version::tls_1_2);

        // Complete a full TLS 1.2 handshake with context A (no client cert).
        wssl_engine client1;
        wssl_engine server_a;
        BOOST_TEST(init_pair(client1, server_a, client_ctx, server_ctx_a));
        BOOST_TEST(test::run_engine_handshake(client1, server_a));

        WOLFSSL_SESSION* sess = wolfSSL_get1_session(client1.native_handle());
        BOOST_TEST(sess != nullptr);
        if (!sess)
            return;

        // Offer that session to context B (require_peer) with no client cert.
        wssl_engine client2;
        wssl_engine server_b;
        BOOST_TEST(init_pair(client2, server_b, client_ctx, server_ctx_b));
        BOOST_TEST_EQ(
            wolfSSL_set_session(client2.native_handle(), sess),
            WOLFSSL_SUCCESS);

        bool const resumed_ok = test::run_engine_handshake(client2, server_b);
        int const reused      = wolfSSL_session_reused(client2.native_handle());
        wolfSSL_SESSION_free(sess);

        BOOST_TEST(!resumed_ok);
        BOOST_TEST_EQ(reused, 0);
    }

#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
    // Verify callbacks must not depend on HAVE_EX_DATA: even when no
    // WOLFSSL_CTX ex_data is available (as on --enable-opensslextra
    // builds without HAVE_EX_DATA), a callback that rejects a trusted
    // certificate must still be invoked and fail the handshake.
    void testVerifyCallbackWithoutExData()
    {
        auto client_ctx = test::make_client_context();
        std::ignore     = client_ctx.set_verify_mode(tls_verify_mode::peer);
        bool called     = false;
        client_ctx.set_verify_callback(
            [&called](bool, verify_context&) -> bool {
                called = true;
                return false;
            });

        auto server_ctx = test::make_server_context();

        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));

#if defined(HAVE_EX_DATA)
#if defined(LIBWOLFSSL_VERSION_HEX) && LIBWOLFSSL_VERSION_HEX >= 0x05009000
        // On wolfSSL 5.9+, wolfSSL_SetCertCbCtx populates store->userCtx
        // even without ex_data. Simulate a non-HAVE_EX_DATA build by
        // clearing all ex_data slots on the WOLFSSL_CTX before handshake.
        WOLFSSL_CTX* wctx = wolfSSL_get_SSL_CTX(client.native_handle());
        BOOST_TEST(wctx != nullptr);
        if (wctx)
        {
            for (int i = 0; i < MAX_EX_DATA; ++i)
                wolfSSL_CTX_set_ex_data(wctx, i, nullptr);
        }
#endif
#endif

        BOOST_TEST(!test::run_engine_handshake(client, server));
        BOOST_TEST(called);
    }

    // If the verify trampoline cannot recover its context data, it must
    // fail closed (reject the certificate) rather than fall back to
    // preverified and silently accept.
    void testVerifyCallbackFailClosedWhenContextMissing()
    {
        auto client_ctx = test::make_client_context();
        std::ignore     = client_ctx.set_verify_mode(tls_verify_mode::peer);
        client_ctx.set_verify_callback(
            [](bool preverified, verify_context&) -> bool {
                return preverified;
            });

        auto server_ctx = test::make_server_context();

        wssl_engine client;
        wssl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));

        WOLFSSL* ssl      = client.native_handle();
        WOLFSSL_CTX* wctx = wolfSSL_get_SSL_CTX(ssl);
        wolfSSL_SetCertCbCtx(ssl, nullptr);
        if (wctx)
        {
            wolfSSL_CTX_SetCertCbCtx(wctx, nullptr);
            for (int i = 0; i < 5; ++i)
                wolfSSL_CTX_set_ex_data(wctx, i, nullptr);
        }

        BOOST_TEST(!test::run_engine_handshake(client, server));
    }
#endif
};

TEST_SUITE(wolfssl_engine_test, "boost.corosio.wolfssl_engine");

} // namespace boost::corosio

#endif
