//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Transport-free unit tests for the OpenSSL record engine: two
// engines shuttle bytes in memory, so every want/ec mapping in
// `perform` is observable directly instead of through a stream.

#include <boost/corosio/tls_context.hpp>

#ifdef BOOST_COROSIO_HAS_OPENSSL

// openssl_category lives with the public stream class
#include <boost/corosio/openssl_stream.hpp>

#include "src/openssl/src/detail/engine.hpp"

#ifdef BOOST_COROSIO_HAS_WOLFSSL
// Vendor-free, so they can join the real OpenSSL headers here.
#include <boost/corosio/wolfssl_stream.hpp>
#include "src/wolfssl/src/detail/engine.hpp"
#endif

// The engine header is vendor-free; this single-vendor TU pulls in
// the real headers itself for the native-handle tests (key update,
// renegotiation).
#include <openssl/err.h>
#ifndef OPENSSL_NO_OCSP
#include <openssl/ocsp.h>
#endif
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "engine_shuttle.hpp"
#include "test_utils.hpp"
#include "test_suite.hpp"

#include <boost/capy/error.hpp>

#include <atomic>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <tuple>

namespace boost::corosio {

namespace {

using detail::engine_op;
using detail::engine_want;
using ossl_engine = detail::openssl::engine;

// Init both engines from cert contexts; contexts are caller-owned
// because the engine caches the native context they carry.
bool
init_pair(
    ossl_engine& client,
    ossl_engine& server,
    tls_context const& client_ctx,
    tls_context const& server_ctx)
{
    return !client.init(client_ctx) && !server.init(server_ctx);
}

} // namespace

struct openssl_engine_test
{
    void testHandshake()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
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
        ossl_engine client;
        ossl_engine server;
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
        ossl_engine client;
        ossl_engine server;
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
        // shutdown parks on input (the retry protocol reaches this
        // state after every flush).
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

        // Reading again keeps reporting eof.
        r = client.perform(engine_op::read, buf, sizeof(buf));
        BOOST_TEST(r.want == engine_want::done);
        BOOST_TEST(r.ec == capy::error::eof);

        // Responding shutdown succeeds immediately (both directions
        // closed) but leaves our close_notify staged: the falsy
        // terminal must still route through the reporting flush.
        r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST(client.received_shutdown());
        BOOST_TEST(client.pending_output() > 0);

        // Writing after our own close_notify is a mapped protocol
        // error (write-side close observation; a ZERO_RETURN through
        // `write` is not constructible: OpenSSL permits half-close
        // writes after only the peer's close_notify). Our staged
        // close_notify makes this a truthy terminal WITH pending
        // output: the verdict must ask for the best-effort flush.
        r = client.perform(engine_op::write, buf, 1);
        BOOST_TEST(r.want == engine_want::output_then_done);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == openssl_category());

        // Deliver the response; the initiator's shutdown completes
        // with success and the received-shutdown bit set.
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);
        r = server.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(!r.ec);
        BOOST_TEST(test::engine_step_done(r.want));
        BOOST_TEST(server.received_shutdown());
    }

    void testShutdownBeforeHandshake()
    {
        // The reachable truthy shutdown terminal: shutdown before any
        // handshake is an OpenSSL-level error, mapped in one place.
        // The SYSCALL-with-empty-queue gate cannot be constructed
        // over memory BIOs, so it is not exercised here.
        auto client_ctx = test::make_client_context();
        ossl_engine client;
        BOOST_TEST(!client.init(client_ctx));
        auto const r = client.perform(engine_op::shutdown, nullptr, 0);
        BOOST_TEST(r.want == engine_want::done);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == openssl_category());
        BOOST_TEST_EQ(client.pending_output(), 0u);
    }

    void testRekeyKeyUpdate()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // TLS 1.3 rekey: the KeyUpdate rides ahead of the next write.
        BOOST_TEST_EQ(
            SSL_key_update(server.native_handle(), SSL_KEY_UPDATE_REQUESTED),
            1);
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

        // The peer's read consumes the KeyUpdate and, because an
        // update was requested, stages its own KeyUpdate response:
        // output-first demands the flush ride with the data.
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

    void testRekeyWriteNeedsRead()
    {
        // The previously-untestable rekey-needs-read path: a TLS 1.2
        // renegotiation driven from `write` must report `input` after
        // its flight is flushed, exactly like the read path. TLS 1.3
        // removed renegotiation and its KeyUpdate never blocks the
        // peer's write, so 1.2 is the only way to reach this mapping.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        BOOST_TEST(!client_ctx.set_max_protocol_version(tls_version::tls_1_2));
        BOOST_TEST(!server_ctx.set_max_protocol_version(tls_version::tls_1_2));
        ossl_engine client;
        ossl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
#ifdef SSL_OP_ALLOW_CLIENT_RENEGOTIATION
        // OpenSSL 3.x refuses client-initiated renegotiation unless
        // the server opts in.
        SSL_set_options(
            server.native_handle(), SSL_OP_ALLOW_CLIENT_RENEGOTIATION);
#endif
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::string got;
        BOOST_TEST(test::engine_send(client, server, "warm"));
        BOOST_TEST(test::engine_recv(server, client, got, 4));

        BOOST_TEST_EQ(SSL_renegotiate(client.native_handle()), 1);

        // The write stages the renegotiation ClientHello and needs
        // the server's answer: flush first.
        char two[2] = {'x', 'x'};
        auto r      = client.perform(engine_op::write, two, sizeof(two));
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST(test::shuttle_bytes(client, server) > 0);

        // Flushed and retried with nothing staged: the write op must
        // park on input. This is the mapping the drivers' rekey
        // comment relies on.
        r = client.perform(engine_op::write, two, sizeof(two));
        BOOST_TEST(!r.ec);
        BOOST_TEST(r.want == engine_want::input);
        BOOST_TEST_EQ(client.pending_output(), 0u);

        // Drive both sides until the write completes; the server
        // keeps reading (its renegotiation is read-driven).
        char buf[128];
        bool wrote = false;
        for (int i = 0; i < 16 && !wrote; ++i)
        {
            auto rs = server.perform(engine_op::read, buf, sizeof(buf));
            BOOST_TEST(!rs.ec);
            test::shuttle_bytes(server, client);
            r = client.perform(engine_op::write, two, sizeof(two));
            BOOST_TEST(!r.ec);
            test::shuttle_bytes(client, server);
            if (test::engine_step_done(r.want))
            {
                BOOST_TEST_EQ(r.bytes, sizeof(two));
                wrote = true;
            }
        }
        BOOST_TEST(wrote);
        BOOST_TEST(test::engine_recv(server, client, got, 2));
        BOOST_TEST(got == "xx");
    }

    void testTruncatedRecordWaitsForInput()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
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

        // An announced close maps the same transport eof to eof.
        BOOST_TEST(
            detail::map_fill_error(
                engine_op::read, make_error_code(capy::error::eof), true) ==
            capy::error::eof);
    }

    void testCorruptRecordMapsError()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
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
        BOOST_TEST(r.ec.category() == openssl_category());
        BOOST_TEST_EQ(r.bytes, 0u);
        // Nor can the session of a failed connection be resumed.
        BOOST_TEST(!client.save_session());
    }

    /** A TLS 1.2 server may give a client no session ID and no ticket. */
    void testServerWithoutSessions()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        test::require_ok(
            client_ctx.set_max_protocol_version(tls_version::tls_1_2));
        auto start_server = [&](ossl_engine& server) {
            BOOST_TEST(!server.init(server_ctx));
            SSL_set_options(server.native_handle(), SSL_OP_NO_TICKET);
            SSL_CTX_set_session_cache_mode(
                SSL_get_SSL_CTX(server.native_handle()), SSL_SESS_CACHE_OFF);
        };
        {
            ossl_engine client;
            ossl_engine server;
            BOOST_TEST(!client.init(client_ctx));
            start_server(server);
            BOOST_TEST(test::run_engine_handshake(client, server));
            BOOST_TEST(!client.save_session());
        }
#ifdef BOOST_COROSIO_HAS_WOLFSSL
        // Not every WolfSSL build can tell, but the next handshake works.
        std::shared_ptr<void> saved;
        for (int i = 0; i < 2; ++i)
        {
            detail::wolfssl::engine client;
            ossl_engine server;
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            start_server(server);
            if (saved)
                client.offer_session(saved.get());
            BOOST_TEST(test::run_engine_handshake(client, server));
            BOOST_TEST(!client.session_reused());
            saved = client.save_session();
        }
#endif
    }

#ifdef BOOST_COROSIO_HAS_WOLFSSL
    /** A WolfSSL client can connect again after it got a large ticket.

        Before 5.7.6, a handshake that offers a TLS 1.3 ticket of more than
        1536 bytes fails. A client certificate can make a ticket that large.
    */
    void testLargeTicket()
    {
        auto const client_ctx = test::make_client_context();
        auto const server_ctx = test::make_server_context();
        auto enlarge          = [](SSL* ssl, void*) {
            static constexpr char data[2000] = {};
            return SSL_SESSION_set1_ticket_appdata(
                SSL_get0_session(ssl), data, sizeof(data));
        };
        std::shared_ptr<void> saved;
        for (int i = 0; i < 2; ++i)
        {
            detail::wolfssl::engine client;
            ossl_engine server;
            BOOST_TEST(
                !client.init(client_ctx, tls_role::client, std::string()));
            BOOST_TEST(!server.init(server_ctx));
            SSL_CTX_set_session_ticket_cb(
                SSL_get_SSL_CTX(server.native_handle()), enlarge, nullptr,
                nullptr);
            if (saved)
                client.offer_session(saved.get());
            BOOST_TEST(test::run_engine_handshake(client, server));
            BOOST_TEST_EQ(client.session_reused(), saved != nullptr);
            std::string got;
            BOOST_TEST(test::engine_send(server, client, "x"));
            BOOST_TEST(test::engine_recv(client, server, got, 1));
            saved = client.save_session();
        }
    }
#endif

    /** A resumed TLS 1.3 client gets a new ticket, but not more time.

        The server does not check that client's certificate again, so all its
        tickets must expire when the first one does, after two hours.
    */
    void testTicketLifetime()
    {
        constexpr unsigned long hour = 3600;
        auto const client_ctx        = test::make_client_context();
        auto const server_ctx        = test::make_server_context();
        std::shared_ptr<void> saved;
        for (bool const resumes : {false, true, true, false})
        {
            ossl_engine client;
            ossl_engine server;
            BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
            if (saved)
                client.offer_session(saved.get());
            else
                // The next connection will use another key exchange group.
                // OpenSSL 3 then replaces the session that its client offers.
                SSL_set1_groups_list(server.native_handle(), "P-384");
            if (resumes)
            {
                // Let an hour pass between the ticket that the server accepts
                // and the one that it sends: move back the expiry that the
                // accepted one carries.
                client.perform(engine_op::handshake_client, nullptr, 0);
                test::shuttle_bytes(client, server);
                server.perform(engine_op::handshake_server, nullptr, 0);
                void* expiry     = nullptr;
                std::size_t size = 0;
                std::ignore      = SSL_SESSION_get0_ticket_appdata(
                    SSL_get0_session(server.native_handle()), &expiry, &size);
                if (BOOST_TEST(size == sizeof(std::time_t)))
                    *static_cast<std::time_t*>(expiry) -= hour;
            }
            BOOST_TEST(test::run_engine_handshake(client, server));
            BOOST_TEST_EQ(server.session_reused(), resumes);

            // The client receives a ticket when it reads. Until then it has
            // none to save, not even the one that it offered.
            BOOST_TEST(!client.save_session());
            std::string got;
            BOOST_TEST(test::engine_send(server, client, "x"));
            BOOST_TEST(test::engine_recv(client, server, got, 1));
            saved = client.save_session();
            if (!BOOST_TEST(saved != nullptr))
                return;
            BOOST_TEST(
                SSL_SESSION_get_ticket_lifetime_hint(
                    static_cast<SSL_SESSION*>(saved.get())) <=
                (resumes ? hour : 2 * hour));
        }
    }

    void testPartialPutInputNoLoss()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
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

    void testWriteWantWrite()
    {
        // The raw WANT_WRITE branch (distinct from the WANT_READ-with-
        // pending-output branch that also yields output_then_retry):
        // filling the BIO pair's fixed-size buffer without draining it
        // leaves no room for even one more record, so SSL_write can't
        // stage anything and reports WANT_WRITE with zero bytes done.
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        std::vector<char> chunk(4096, 'x');
        detail::engine_result r{engine_want::done, {}, 0};
        int i = 0;
        for (; i < 64; ++i)
        {
            r = client.perform(engine_op::write, chunk.data(), chunk.size());
            BOOST_TEST(!r.ec);
            if (r.want == engine_want::output_then_retry && r.bytes == 0)
                break;
        }
        BOOST_TEST(i < 64);
        BOOST_TEST(r.want == engine_want::output_then_retry);
        BOOST_TEST_EQ(r.bytes, 0u);
        BOOST_TEST(client.pending_output() > 0);
    }

    void testHandshakeFatalGarbageInput()
    {
        // A handshake fed non-TLS bytes hits a fatal decode error. Which
        // OpenSSL build sends a fatal alert before giving up (queuing
        // output) versus rejects the malformed record header outright
        // (queuing nothing) depends on exactly where in the record-parse
        // state machine a given version detects the garbage, so only the
        // driver's want/pending_output() contract is portable here, not
        // one specific want.
        auto server_ctx = test::make_server_context();
        ossl_engine server;
        BOOST_TEST(!server.init(server_ctx));

        unsigned char garbage[64];
        for (std::size_t i = 0; i < sizeof(garbage); ++i)
            garbage[i] = static_cast<unsigned char>(i * 37 + 11);
        BOOST_TEST_EQ(
            server.put_input(garbage, sizeof(garbage)), sizeof(garbage));

        auto const r = server.perform(engine_op::handshake_server, nullptr, 0);
        BOOST_TEST(r.ec);
        BOOST_TEST(r.ec.category() == openssl_category());
        BOOST_TEST_EQ(r.bytes, 0u);
        if (server.pending_output() > 0)
            BOOST_TEST(r.want == engine_want::output_then_done);
        else
            BOOST_TEST(r.want == engine_want::done);
    }

    void testResetDrainsStaleInputAndOutput()
    {
        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        ossl_engine client;
        ossl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));

        // Stage unconsumed outbound ciphertext on server (in int_bio -> ext_bio_).
        std::string const msg = "unsent payload before reset";
        auto rw               = server.perform(
            engine_op::write, const_cast<char*>(msg.data()), msg.size());
        BOOST_TEST(!rw.ec);
        BOOST_TEST(server.pending_output() > 0);

        // Stage unconsumed inbound wire bytes on server (in ext_bio_ -> int_bio).
        unsigned char garbage[256];
        for (std::size_t i = 0; i < sizeof(garbage); ++i)
            garbage[i] = static_cast<unsigned char>(i * 37 + 11);
        BOOST_TEST_EQ(
            server.put_input(garbage, sizeof(garbage)), sizeof(garbage));
        BOOST_TEST(BIO_ctrl_pending(SSL_get_rbio(server.native_handle())) > 0);

        // Reset both engines: both BIO directions must be empty.
        server.reset();
        client.reset();
        BOOST_TEST_EQ(server.pending_output(), 0u);
        BOOST_TEST_EQ(
            BIO_ctrl_pending(SSL_get_rbio(server.native_handle())), 0u);

        // A fresh handshake and app data transfer must succeed cleanly
        // without being corrupted by the pre-reset bytes.
        BOOST_TEST(test::run_engine_handshake(client, server));
        std::string got;
        BOOST_TEST(test::engine_send(client, server, "after-reset"));
        BOOST_TEST(test::engine_recv(server, client, got, 11));
        BOOST_TEST(got == "after-reset");

        // Also cover reset after a failed handshake that left trailing
        // unconsumed garbage in the inbound BIO.
        server.reset();
        client.reset();
        BOOST_TEST_EQ(
            server.put_input(garbage, sizeof(garbage)), sizeof(garbage));
        auto const rf = server.perform(engine_op::handshake_server, nullptr, 0);
        BOOST_TEST(rf.ec);

        server.reset();
        BOOST_TEST_EQ(server.pending_output(), 0u);
        BOOST_TEST_EQ(
            BIO_ctrl_pending(SSL_get_rbio(server.native_handle())), 0u);
        BOOST_TEST(test::run_engine_handshake(client, server));
    }

    /** A malformed staple does not fail a client that ignores staples.

        The client here asks for a staple but checks none. OpenSSL 3.6
        parses the response as the server staples it.
    */
    void testGarbageStapleFailsNoHandshakeByItself()
    {
        if (!openssl_supports_ocsp(tls_role::server))
            return;
        for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
        {
            auto client_ctx = test::make_stapling_client_context(v, false);
            auto server_ctx =
                test::make_stapling_server_context("not an OCSP response");
            ossl_engine client;
            ossl_engine server;
            BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
            SSL* ssl = client.native_handle();
            SSL_CTX_set_tlsext_status_cb(SSL_get_SSL_CTX(ssl), nullptr);
            BOOST_TEST_EQ(
                SSL_set_tlsext_status_type(ssl, TLSEXT_STATUSTYPE_ocsp), 1);
            BOOST_TEST(test::run_engine_handshake(client, server));
        }
    }

#ifndef OPENSSL_NO_OCSP
    /** A stream reused as a client does not pass on a peer's request.

        The engine is first a server for a client whose staple request
        names a responder and carries an extension.
    */
    void testStatusRequestNotCarriedIntoClientRole()
    {
        auto peer_ctx =
            test::make_stapling_client_context(tls_version::tls_1_3);
        auto ctx = test::make_stapling_server_context(
            test::as_bytes(test::ocsp_good_response));
        ctx.set_require_ocsp_staple(true);
        ossl_engine peer;
        ossl_engine engine;
        BOOST_TEST(init_pair(peer, engine, peer_ctx, ctx));

        SSL* ssl        = peer.native_handle();
        OCSP_RESPID* id = OCSP_RESPID_new();
        BOOST_TEST_EQ(
            OCSP_RESPID_set_by_name(
                id, SSL_get_certificate(engine.native_handle())),
            1);
        STACK_OF(OCSP_RESPID)* ids = sk_OCSP_RESPID_new_null();
        sk_OCSP_RESPID_push(ids, id);
        STACK_OF(X509_EXTENSION)* exts = sk_X509_EXTENSION_new_null();
        sk_X509_EXTENSION_push(
            exts,
            X509V3_EXT_conf_nid(
                nullptr, nullptr, NID_basic_constraints, "CA:FALSE"));
        SSL_set_tlsext_status_type(ssl, TLSEXT_STATUSTYPE_ocsp);
        SSL_set_tlsext_status_ids(ssl, ids);
        SSL_set_tlsext_status_exts(ssl, exts);
        BOOST_TEST(test::run_engine_handshake(peer, engine));

        // The server role keeps what it parsed, past a reset.
        engine.reset();
        ids  = nullptr;
        exts = nullptr;
        SSL_get_tlsext_status_ids(engine.native_handle(), &ids);
        SSL_get_tlsext_status_exts(engine.native_handle(), &exts);
        BOOST_TEST(ids != nullptr);
        BOOST_TEST(exts != nullptr);

        BOOST_TEST(!engine.prepare(ctx, tls_role::client, ""));
        SSL_get_tlsext_status_ids(engine.native_handle(), &ids);
        SSL_get_tlsext_status_exts(engine.native_handle(), &exts);
        BOOST_TEST(ids == nullptr);
        BOOST_TEST(exts == nullptr);
    }

    // A P-256 key, owned by the caller.
    static EVP_PKEY* make_key()
    {
        EVP_PKEY* key     = nullptr;
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        BOOST_TEST(
            ctx && EVP_PKEY_keygen_init(ctx) == 1 &&
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(
                ctx, NID_X9_62_prime256v1) == 1 &&
            EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        return key;
    }

    // An RSA key, owned by the caller.
    static EVP_PKEY* make_rsa_key(int bits)
    {
        EVP_PKEY* key     = nullptr;
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
        BOOST_TEST(
            ctx && EVP_PKEY_keygen_init(ctx) == 1 &&
            EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, bits) == 1 &&
            EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        return key;
    }

    // An Ed25519 key, owned by the caller.
    static EVP_PKEY* make_ed25519_key()
    {
        EVP_PKEY* key     = nullptr;
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
        BOOST_TEST(
            ctx && EVP_PKEY_keygen_init(ctx) == 1 &&
            EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        return key;
    }

    // A certificate, valid for the hour around now, owned by the caller.
    // A `responder` may sign OCSP responses for its issuer.
    static X509* make_cert(
        char const* subject,
        EVP_PKEY* key,
        char const* issuer,
        EVP_PKEY* issuer_key,
        long serial,
        bool ca,
        EVP_MD const* md = EVP_sha256(),
        bool responder   = false)
    {
        X509* cert = X509_new();
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
        X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
        auto set_name = [cert](auto set, char const* cn) {
            X509_NAME* name = X509_NAME_new();
            X509_NAME_add_entry_by_txt(
                name, "CN", MBSTRING_ASC,
                reinterpret_cast<unsigned char const*>(cn), -1, -1, 0);
            set(cert, name);
            X509_NAME_free(name);
        };
        set_name(X509_set_subject_name, subject);
        set_name(X509_set_issuer_name, issuer);
        X509_set_pubkey(cert, key);
        X509_EXTENSION* ext = X509V3_EXT_conf_nid(
            nullptr, nullptr, NID_basic_constraints,
            ca ? "critical,CA:TRUE" : "critical,CA:FALSE");
        X509_add_ext(cert, ext, -1);
        X509_EXTENSION_free(ext);
        if (responder)
        {
            ext = X509V3_EXT_conf_nid(
                nullptr, nullptr, NID_ext_key_usage, "OCSPSigning");
            X509_add_ext(cert, ext, -1);
            X509_EXTENSION_free(ext);
        }
        BOOST_TEST(X509_sign(cert, issuer_key, md) > 0);
        return cert;
    }

    // What `write` writes to a BIO.
    template<class Write>
    static std::string to_pem(Write write)
    {
        BIO* bio = BIO_new(BIO_s_mem());
        write(bio);
        char* p      = nullptr;
        long const n = BIO_get_mem_data(bio, &p);
        std::string out(p, static_cast<std::size_t>(n));
        BIO_free(bio);
        return out;
    }

    static std::string to_pem(X509* cert)
    {
        return to_pem([cert](BIO* bio) { PEM_write_bio_X509(bio, cert); });
    }

    static std::string to_pem(EVP_PKEY* key)
    {
        return to_pem([key](BIO* bio) {
            PEM_write_bio_PrivateKey(
                bio, key, nullptr, nullptr, 0, nullptr, nullptr);
        });
    }

    // A response, signed by `ca`, that reports `leaf` as `status`.
    static std::string
    make_staple(X509* leaf, X509* ca, EVP_PKEY* ca_key, int status)
    {
        return make_staple(leaf, ca, status, ca, ca_key, EVP_sha256());
    }

    // A response, signed by `signer`, that reports `leaf`, which `ca`
    // issued, as `status`. It holds the signer's certificate unless that
    // is `ca`. `pss` signs with RSA-PSS.
    static std::string make_staple(
        X509* leaf,
        X509* ca,
        int status,
        X509* signer,
        EVP_PKEY* signer_key,
        EVP_MD const* md,
        bool pss = false)
    {
        OCSP_BASICRESP* bs         = OCSP_BASICRESP_new();
        OCSP_CERTID* id            = OCSP_cert_to_id(nullptr, leaf, ca);
        ASN1_GENERALIZEDTIME* from = ASN1_GENERALIZEDTIME_adj(
            nullptr, std::time(nullptr), 0, -60);
        ASN1_GENERALIZEDTIME* to = ASN1_GENERALIZEDTIME_adj(
            nullptr, std::time(nullptr), 0, 3600);
        OCSP_basic_add1_status(bs, id, status, 0, from, from, to);
        EVP_MD_CTX* md_ctx    = EVP_MD_CTX_new();
        EVP_PKEY_CTX* key_ctx = nullptr;
        BOOST_TEST_EQ(
            EVP_DigestSignInit(md_ctx, &key_ctx, md, nullptr, signer_key), 1);
        if (pss)
            BOOST_TEST(
                EVP_PKEY_CTX_set_rsa_padding(
                    key_ctx, RSA_PKCS1_PSS_PADDING) > 0);
        BOOST_TEST_EQ(
            OCSP_basic_sign_ctx(
                bs, signer, md_ctx, nullptr,
                signer == ca ? OCSP_NOCERTS : 0),
            1);
        EVP_MD_CTX_free(md_ctx);
        OCSP_RESPONSE* resp =
            OCSP_response_create(OCSP_RESPONSE_STATUS_SUCCESSFUL, bs);
        unsigned char* der = nullptr;
        int const n        = i2d_OCSP_RESPONSE(resp, &der);
        std::string out(
            reinterpret_cast<char*>(der), static_cast<std::size_t>(n));
        OPENSSL_free(der);
        OCSP_RESPONSE_free(resp);
        OCSP_BASICRESP_free(bs);
        OCSP_CERTID_free(id);
        ASN1_GENERALIZEDTIME_free(from);
        ASN1_GENERALIZEDTIME_free(to);
        return out;
    }

    /** A server may send another copy of the CA that issued its leaf.

        Here an old CA the client does not trust cross-signed the CA.
        The leaf chains to the trusted copy, and so must the signer of
        a good staple; one that is not good is still rejected.
    */
    void testStapleWithCrossSignedIssuer()
    {
        if (!openssl_supports_ocsp(tls_role::server))
            return;
        EVP_PKEY* ca_key   = make_key();
        EVP_PKEY* old_key  = make_key();
        EVP_PKEY* leaf_key = make_key();
        X509* ca    = make_cert("New CA", ca_key, "New CA", ca_key, 1, true);
        X509* cross = make_cert("New CA", ca_key, "Old CA", old_key, 2, true);
        X509* leaf  = make_cert("leaf", leaf_key, "New CA", ca_key, 3, false);

        for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
            for (int status :
                 {V_OCSP_CERTSTATUS_GOOD, V_OCSP_CERTSTATUS_UNKNOWN})
            {
                auto client_ctx = test::make_stapling_client_context(v);
                test::require_ok(
                    client_ctx.add_certificate_authority(to_pem(ca)));

                tls_context server_ctx;
                test::require_ok(server_ctx.use_certificate_chain(
                    to_pem(leaf) + to_pem(cross)));
                test::require_ok(server_ctx.use_private_key(
                    to_pem(leaf_key), tls_file_format::pem));
                test::require_ok(server_ctx.set_ocsp_staple(
                    make_staple(leaf, ca, ca_key, status)));

                ossl_engine client;
                ossl_engine server;
                BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
                BOOST_TEST(
                    !client.prepare(client_ctx, tls_role::client, ""));
                BOOST_TEST(
                    !server.prepare(server_ctx, tls_role::server, ""));
                BOOST_TEST_EQ(
                    test::run_engine_handshake(client, server),
                    status == V_OCSP_CERTSTATUS_GOOD);
            }

        X509_free(leaf);
        X509_free(cross);
        X509_free(ca);
        EVP_PKEY_free(leaf_key);
        EVP_PKEY_free(old_key);
        EVP_PKEY_free(ca_key);
    }

    /** A certificate that is not a CA cannot vouch for one it signed.

        The issuer here chains to a trusted CA, but may not issue
        certificates. The client accepts the chain, through a verify
        callback or because it verifies none, but not the staple.
    */
    void testStapleFromNonCaIssuer()
    {
        if (!openssl_supports_ocsp(tls_role::server))
            return;
        EVP_PKEY* ca_key   = make_key();
        EVP_PKEY* mid_key  = make_key();
        EVP_PKEY* leaf_key = make_key();
        X509* ca   = make_cert("CA", ca_key, "CA", ca_key, 1, true);
        X509* leaf = make_cert("leaf", leaf_key, "mid", mid_key, 3, false);

        for (bool mid_is_ca : {true, false})
        {
            X509* mid = make_cert("mid", mid_key, "CA", ca_key, 2, mid_is_ca);
            for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
                for (auto mode : {tls_verify_mode::none, tls_verify_mode::peer})
                    for (bool require : {false, true})
                    {
                        auto client_ctx =
                            test::make_stapling_client_context(v, require);
                        test::require_ok(
                            client_ctx.add_certificate_authority(to_pem(ca)));
                        test::require_ok(client_ctx.set_verify_mode(mode));
                        client_ctx.set_verify_callback(
                            [](bool, verify_context&) { return true; });

                        tls_context server_ctx;
                        test::require_ok(server_ctx.use_certificate_chain(
                            to_pem(leaf) + to_pem(mid)));
                        test::require_ok(server_ctx.use_private_key(
                            to_pem(leaf_key), tls_file_format::pem));
                        test::require_ok(server_ctx.set_ocsp_staple(make_staple(
                            leaf, mid, mid_key, V_OCSP_CERTSTATUS_GOOD)));

                        ossl_engine client;
                        ossl_engine server;
                        BOOST_TEST(
                            init_pair(client, server, client_ctx, server_ctx));
                        BOOST_TEST(
                            !client.prepare(client_ctx, tls_role::client, ""));
                        BOOST_TEST(
                            !server.prepare(server_ctx, tls_role::server, ""));
                        BOOST_TEST_EQ(
                            test::run_engine_handshake(client, server),
                            mid_is_ca || !require);
                    }
            X509_free(mid);
        }

        X509_free(leaf);
        X509_free(ca);
        EVP_PKEY_free(leaf_key);
        EVP_PKEY_free(mid_key);
        EVP_PKEY_free(ca_key);
    }

    /** A staple must be as strong as the security level asks.

        The level applies to the response's signature, to the key that
        made it and to the certificate of a responder. At level 0, the
        client accepts the same staples, so only the level rejects them.
    */
    void testStapleSecurityLevel()
    {
        if (!openssl_supports_ocsp(tls_role::server))
            return;
        EVP_PKEY* ca_key   = make_rsa_key(2048);
        EVP_PKEY* ed_key   = make_ed25519_key();
        EVP_PKEY* leaf_key = make_key();
        EVP_PKEY* resp_key = make_key();
        EVP_PKEY* weak_key = make_rsa_key(1024);
        X509* ca   = make_cert("CA", ca_key, "CA", ca_key, 1, true);
        X509* leaf = make_cert("leaf", leaf_key, "CA", ca_key, 2, false);
        X509* ed_ca =
            make_cert("Ed CA", ed_key, "Ed CA", ed_key, 3, true, nullptr);
        X509* ed_leaf = make_cert(
            "leaf", leaf_key, "Ed CA", ed_key, 4, false, nullptr);
        X509* responder = make_cert(
            "responder", resp_key, "CA", ca_key, 5, false, EVP_sha256(), true);
        X509* sha1_responder = make_cert(
            "responder", resp_key, "CA", ca_key, 6, false, EVP_sha1(), true);
        X509* weak_responder = make_cert(
            "responder", weak_key, "CA", ca_key, 7, false, EVP_sha256(), true);

        auto expect = [&](bool strong, X509* issuer, X509* cert,
                          std::string const& staple) {
            for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
                for (int level : {0, 2})
                {
                    auto client_ctx = test::make_stapling_client_context(v);
                    test::require_ok(
                        client_ctx.add_certificate_authority(to_pem(issuer)));
                    test::require_ok(client_ctx.set_ciphersuites(
                        "DEFAULT:@SECLEVEL=" + std::to_string(level)));

                    tls_context server_ctx;
                    test::require_ok(
                        server_ctx.use_certificate_chain(to_pem(cert)));
                    test::require_ok(server_ctx.use_private_key(
                        to_pem(leaf_key), tls_file_format::pem));
                    test::require_ok(server_ctx.set_ocsp_staple(staple));

                    ossl_engine client;
                    ossl_engine server;
                    BOOST_TEST(
                        init_pair(client, server, client_ctx, server_ctx));
                    BOOST_TEST(
                        !client.prepare(client_ctx, tls_role::client, ""));
                    BOOST_TEST(
                        !server.prepare(server_ctx, tls_role::server, ""));
                    BOOST_TEST_EQ(
                        test::run_engine_handshake(client, server),
                        strong || level == 0);
                }
        };
        auto staple = [&](X509* signer, EVP_PKEY* key, EVP_MD const* md,
                          bool pss = false) {
            return make_staple(
                leaf, ca, V_OCSP_CERTSTATUS_GOOD, signer, key, md, pss);
        };

        expect(true, ca, leaf, staple(ca, ca_key, EVP_sha256()));
        expect(false, ca, leaf, staple(ca, ca_key, EVP_sha1()));
        expect(false, ca, leaf, staple(ca, ca_key, EVP_md5()));
        expect(true, ca, leaf, staple(ca, ca_key, EVP_sha256(), true));
        expect(false, ca, leaf, staple(ca, ca_key, EVP_sha1(), true));

        expect(true, ca, leaf, staple(responder, resp_key, EVP_sha256()));
        expect(false, ca, leaf, staple(responder, resp_key, EVP_sha1()));
        expect(false, ca, leaf, staple(sha1_responder, resp_key, EVP_sha256()));
        expect(false, ca, leaf, staple(weak_responder, weak_key, EVP_sha256()));

        // Ed25519 has no separate digest.
        expect(
            true, ed_ca, ed_leaf,
            make_staple(
                ed_leaf, ed_ca, V_OCSP_CERTSTATUS_GOOD, ed_ca, ed_key,
                nullptr));

        for (X509* x : {ca, leaf, ed_ca, ed_leaf, responder, sha1_responder,
                        weak_responder})
            X509_free(x);
        for (EVP_PKEY* k : {ca_key, ed_key, leaf_key, resp_key, weak_key})
            EVP_PKEY_free(k);
    }
#endif

#ifdef BOOST_COROSIO_HAS_WOLFSSL
    /** A WolfSSL server staples over TLS 1.2.

        A WolfSSL client requires a staple only over TLS 1.3, so the client
        here is OpenSSL. It refuses a TLS 1.2 server that sends no
        renegotiation_info, as CMake builds of WolfSSL 5.9 do not, unless
        told otherwise through its session. So this test is here and not
        in the cross-backend suites, which cannot use the OpenSSL headers.
    */
    void testWolfsslServerStaplesOverTls12()
    {
        if (!openssl_supports_ocsp(tls_role::client) ||
            !wolfssl_supports_ocsp(tls_role::server))
            return;
        auto expect = [](bool ok, tls_context const& server_ctx) {
            auto client_ctx =
                test::make_stapling_client_context(tls_version::tls_1_2);
            ossl_engine client;
            detail::wolfssl::engine server;
            BOOST_TEST(!client.init(client_ctx));
            BOOST_TEST(!client.prepare(client_ctx, tls_role::client, ""));
            SSL_set_options(
                client.native_handle(), SSL_OP_LEGACY_SERVER_CONNECT);
            BOOST_TEST(
                !server.init(server_ctx, tls_role::server, std::string()));
            BOOST_TEST_EQ(test::run_engine_handshake(client, server), ok);
            if (ok)
                BOOST_TEST_EQ(
                    SSL_version(client.native_handle()), TLS1_2_VERSION);
        };

        expect(
            true,
            test::make_stapling_server_context(
                test::as_bytes(test::ocsp_good_response)));
        expect(
            true,
            test::make_stapling_server_context(
                test::make_large_ocsp_response()));
        expect(
            true,
            test::make_chain_stapling_server_context(
                test::as_bytes(test::ocsp_chain_good_response)));
        expect(false, test::make_stapling_server_context({}));
        expect(
            false,
            test::make_stapling_server_context(
                test::as_bytes(test::ocsp_revoked_response)));
    }
#endif

    void run()
    {
        testConcurrentContextInit();
        testHandshake();
        testAppDataBothDirections();
        testCloseNotifySequence();
        testShutdownBeforeHandshake();
        testRekeyKeyUpdate();
        testRekeyWriteNeedsRead();
        testWriteWantWrite();
        testHandshakeFatalGarbageInput();
        testResetDrainsStaleInputAndOutput();
        testTruncatedRecordWaitsForInput();
        testCorruptRecordMapsError();
        testServerWithoutSessions();
#ifdef BOOST_COROSIO_HAS_WOLFSSL
        testLargeTicket();
#endif
        testTicketLifetime();
        testPartialPutInputNoLoss();
        testDerCertificateAndKey();
        testPasswordTruncation();
        testGarbageDerCertificateFailsSetup();
        testGarbageCertificateChainFailsSetup();
        testCorruptIntermediateInChainFailsSetup();
        testMismatchedCertAndKeyFailsSetup();
        testInvertedVersionWindowFailsSetup();
        testGarbagePrivateKeyFailsSetup();
        testGarbageCaFailsSetup();
        testNonPemCaFailsSetup();
        testEmptyCaFailsSetup();
        testCorruptCaInBundleFailsSetup();
        testGarbagePkcs12FailsSetup();
        testGarbageCrlFailsSetup();
        testDuplicateCrlAllowedAndClearsErrorQueue();
        testInvalidCipherListFailsSetup();
        testInvalidTls13CiphersuitesFailsSetup();
        testInvalidCipherClearsErrorQueue();
        testGarbageStapleFailsNoHandshakeByItself();
#ifdef BOOST_COROSIO_HAS_WOLFSSL
        testWolfsslServerStaplesOverTls12();
#endif
#ifndef OPENSSL_NO_OCSP
        testStatusRequestNotCarriedIntoClientRole();
        testStapleWithCrossSignedIssuer();
        testStapleFromNonCaIssuer();
        testStapleSecurityLevel();
#endif
    }

    // Convert a PEM cert/key fixture to DER with OpenSSL itself so the
    // engine's DER decode branch handles real input.
    static std::string pem_cert_to_der(char const* pem)
    {
        BIO* bio   = BIO_new_mem_buf(pem, -1);
        X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (!cert)
            return {};
        unsigned char* der = nullptr;
        int len            = i2d_X509(cert, &der);
        std::string out;
        if (len > 0)
            out.assign(reinterpret_cast<char*>(der), std::size_t(len));
        OPENSSL_free(der);
        X509_free(cert);
        return out;
    }

    static std::string pem_key_to_der(char const* pem)
    {
        BIO* bio      = BIO_new_mem_buf(pem, -1);
        EVP_PKEY* key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
        BIO_free(bio);
        if (!key)
            return {};
        unsigned char* der = nullptr;
        int len            = i2d_PrivateKey(key, &der);
        std::string out;
        if (len > 0)
            out.assign(reinterpret_cast<char*>(der), std::size_t(len));
        OPENSSL_free(der);
        EVP_PKEY_free(key);
        return out;
    }

    void testDerCertificateAndKey()
    {
        auto cert_der = pem_cert_to_der(test::server_cert_pem);
        auto key_der  = pem_key_to_der(test::server_key_pem);
        BOOST_TEST(!cert_der.empty());
        BOOST_TEST(!key_der.empty());

        tls_context server_ctx;
        BOOST_TEST(!server_ctx.use_certificate(cert_der, tls_file_format::der));
        BOOST_TEST(!server_ctx.use_private_key(key_der, tls_file_format::der));
        BOOST_TEST(!server_ctx.set_verify_mode(tls_verify_mode::none));

        auto client_ctx = test::make_client_context();
        ossl_engine client;
        ossl_engine server;
        BOOST_TEST(init_pair(client, server, client_ctx, server_ctx));
        BOOST_TEST(test::run_engine_handshake(client, server));
    }

    // A password longer than OpenSSL's callback buffer is truncated,
    // which then fails the key decrypt; the context build must latch
    // the failure so the driver refuses the handshake.
    void testPasswordTruncation()
    {
        tls_context ctx;
        BOOST_TEST(
            !ctx.use_certificate(test::server_cert_pem, tls_file_format::pem));
        ctx.set_password_callback([](std::size_t, tls_password_purpose) {
            return std::string(4096, 'x');
        });
        // The oversized password may fail here or latch for init().
        std::ignore = ctx.use_private_key(
            test::encrypted_server_key_pem, tls_file_format::pem);

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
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

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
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

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A private key that does not parse must fail setup rather than
    // handshake without a usable key.
    void testGarbagePrivateKeyFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore = ctx.use_private_key(
            "-----BEGIN PRIVATE KEY-----\nnope\n-----END PRIVATE KEY-----\n",
            tls_file_format::pem);

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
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

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A trust anchor with no PEM block at all must fail setup.
    void testNonPemCaFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority("not a certificate");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // An empty trust anchor must fail setup.
    void testEmptyCaFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority("");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A corrupt certificate after a valid one fails the whole bundle.
    void testCorruptCaInBundleFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.add_certificate_authority(
            std::string(test::ca_cert_pem) +
            "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A PKCS#12 bundle that does not decode must fail setup closed, not
    // leave the context silently credential-less.
    void testGarbagePkcs12FailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.use_pkcs12("not-a-pkcs12-bundle", "password");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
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

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A cipher list OpenSSL rejects must fail setup.
    void testInvalidCipherListFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.set_ciphersuites("this-is-not-a-cipher");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // Concurrent lazy initialization of distinct tls_context instances
    // must not race on the global ex_data index, and every context must
    // still invoke its verify callback and SNI callback.
    void testConcurrentContextInit()
    {
#if defined(__SANITIZE_THREAD__)
        return;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
        return;
#endif
#endif
        // Pre-initialize OpenSSL so worker threads do not serialize on
        // one-time library init before reaching sni_ctx_data_index.
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
        OPENSSL_init_ssl(0, nullptr);
#endif

        constexpr int num_threads = 8;
        std::atomic<int> ready{0};

        std::atomic<int> init_ok{0};
        std::atomic<int> handshake_ok{0};
        std::atomic<int> verify_called{0};
        std::atomic<int> sni_called{0};

        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (int i = 0; i < num_threads; ++i)
        {
            threads.emplace_back([&] {
                auto client_ctx = test::make_client_context();
                auto server_ctx = test::make_server_context();
                std::atomic<bool> this_verify{false};
                std::atomic<bool> this_sni{false};
                client_ctx.set_verify_callback(
                    [&this_verify](bool preverified, verify_context&) -> bool {
                        this_verify.store(true, std::memory_order_relaxed);
                        return preverified;
                    });
                server_ctx.set_servername_callback(
                    [&this_sni](std::string_view) -> bool {
                        this_sni.store(true, std::memory_order_relaxed);
                        return true;
                    });

                ready.fetch_add(1, std::memory_order_relaxed);
                while (ready.load(std::memory_order_relaxed) < num_threads)
                    std::this_thread::yield();

                ossl_engine client;
                ossl_engine server;
                if (!client.prepare(
                        client_ctx, tls_role::client, "www.example.com") &&
                    !server.prepare(server_ctx, tls_role::server, {}))
                {
                    init_ok.fetch_add(1, std::memory_order_relaxed);
                    if (test::run_engine_handshake(client, server))
                        handshake_ok.fetch_add(1, std::memory_order_relaxed);
                }
                if (this_verify.load(std::memory_order_relaxed))
                    verify_called.fetch_add(1, std::memory_order_relaxed);
                if (this_sni.load(std::memory_order_relaxed))
                    sni_called.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& t : threads)
            t.join();

        BOOST_TEST_EQ(init_ok.load(), num_threads);
        BOOST_TEST_EQ(handshake_ok.load(), num_threads);
        BOOST_TEST_EQ(verify_called.load(), num_threads);
        BOOST_TEST_EQ(sni_called.load(), num_threads);
    }

    // A TLS 1.3 ciphersuite string OpenSSL rejects must fail setup.
    void testInvalidTls13CiphersuitesFailsSetup()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        std::ignore = ctx.set_ciphersuites_tls13("TLS_NOT_A_REAL_SUITE");

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A certificate chain whose leaf fails to parse must fail setup.
    void testGarbageCertificateChainFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.use_certificate_chain("not a certificate");
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
    }

    // A corrupt intermediate certificate after a valid leaf in a chain
    // must fail setup rather than silently sending a partial chain.
    void testCorruptIntermediateInChainFailsSetup()
    {
        tls_context ctx;
        std::ignore = ctx.use_certificate_chain(
            std::string(test::chain_server_cert_pem) +
            "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n");
        std::ignore = ctx.use_private_key(
            test::chain_server_key_pem, tls_file_format::pem);

        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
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

            ossl_engine eng;
            BOOST_TEST(!eng.init(ctx));
            BOOST_TEST(!!eng.check_context());
        }
        {
            tls_context ctx;
            std::ignore = ctx.use_certificate_chain(test::server_fullchain_pem);
            std::ignore = ctx.use_private_key(
                test::server_key_pem, tls_file_format::pem);

            ossl_engine eng;
            BOOST_TEST(!eng.init(ctx));
            BOOST_TEST(!!eng.check_context());
        }
    }

    // Adding the same CRL twice is tolerated (already in hash table) and
    // leaves OpenSSL's thread-local error queue clean.
    void testDuplicateCrlAllowedAndClearsErrorQueue()
    {
        tls_context ctx;
        std::ignore =
            ctx.use_certificate(test::server_cert_pem, tls_file_format::pem);
        std::ignore =
            ctx.use_private_key(test::server_key_pem, tls_file_format::pem);
        ctx.set_revocation_policy(tls_revocation_policy::hard_fail);
        std::ignore = ctx.add_crl(test::revoked_crl_pem);
        std::ignore = ctx.add_crl(test::revoked_crl_pem);

        ERR_clear_error();
        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!eng.check_context());
        BOOST_TEST_EQ(ERR_peek_error(), 0ul);
    }

    // A failing cipher list in openssl_native_context must leave the
    // thread-local OpenSSL error queue empty.
    void testInvalidCipherClearsErrorQueue()
    {
        tls_context ctx;
        std::ignore = ctx.set_ciphersuites("NOT_A_VALID_CIPHER_SPEC");

        ERR_clear_error();
        ossl_engine eng;
        BOOST_TEST(!eng.init(ctx));
        BOOST_TEST(!!eng.check_context());
        BOOST_TEST_EQ(ERR_peek_error(), 0ul);
    }
};

TEST_SUITE(openssl_engine_test, "boost.corosio.openssl_engine");

} // namespace boost::corosio

#endif
