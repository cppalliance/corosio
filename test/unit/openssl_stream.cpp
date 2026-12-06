//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/openssl_stream.hpp>
#ifdef BOOST_COROSIO_HAS_WOLFSSL
#include <boost/corosio/wolfssl_stream.hpp>
#endif

#include <boost/capy/read.hpp>

#include "must.hpp"
#include "tls_stream_tests.hpp"

#ifdef BOOST_COROSIO_HAS_OPENSSL

#include "temp_path.hpp"

#include <fstream>

namespace boost::corosio {

// Callable wrapper for passing to test helper templates
struct openssl_stream_factory
{
    auto operator()(tcp_socket& s, tls_context const& ctx) const
    {
        return openssl_stream(&s, ctx);
    }

    auto operator()(corosio::test::mocket& s, tls_context const& ctx) const
    {
        return openssl_stream(&s, ctx);
    }

    auto operator()(test::gated_stream& s, tls_context const& ctx) const
    {
        return openssl_stream(&s, ctx);
    }

    auto operator()(test::partial_error_stream& s, tls_context const& ctx) const
    {
        return openssl_stream(&s, ctx);
    }
};

struct eof_with_data_stream
{
    corosio::test::mocket* m_;
    bool inject_eof_ = false;

    template<class MutableBufferSequence>
    capy::task<capy::results<std::size_t>>
    read_some(MutableBufferSequence buffers)
    {
        auto [ec, n] = co_await m_->read_some(buffers);
        if (inject_eof_ && !ec && n > 0)
        {
            inject_eof_ = false;
            co_return {capy::error::eof, n};
        }
        co_return {ec, n};
    }

    template<class ConstBufferSequence>
    capy::task<capy::results<std::size_t>>
    write_some(ConstBufferSequence buffers)
    {
        co_return co_await m_->write_some(buffers);
    }
};

struct openssl_stream_test
{
    static constexpr openssl_stream_factory make_stream{};

    // Context modes supported by OpenSSL (includes anon ciphers)
    static constexpr std::array<test::context_mode, 3> all_modes = {
        test::context_mode::anon, test::context_mode::shared_cert,
        test::context_mode::separate_cert};

    static constexpr std::array<test::context_mode, 2> cert_modes = {
        test::context_mode::shared_cert, test::context_mode::separate_cert};

    void testName()
    {
        using namespace test;

        io_context ioc;
        auto ctx = make_anon_context();
        tcp_socket sock(ioc);
        openssl_stream stream(&sock, ctx);

        BOOST_TEST(stream.name() == "openssl");
    }

    /** Exercise next_layer() accessors (const and non-const). */
    void testNextLayer()
    {
        using namespace test;

        io_context ioc;
        auto ctx = make_anon_context();
        tcp_socket sock(ioc);
        openssl_stream stream(&sock, ctx);

        // Non-const overload via mutable stream.
        [[maybe_unused]] capy::any_stream& mutable_next = stream.next_layer();

        // Const overload via reference to const.
        openssl_stream const& cref                          = stream;
        [[maybe_unused]] capy::any_stream const& const_next = cref.next_layer();

        BOOST_TEST(&mutable_next == &const_next);
    }

    /** Test that OpenSSL errors carry the OpenSSL category.

        Errors from the OpenSSL error queue must render readable messages,
        not "Unknown error <packed code>" via the system category.
    */
    void testErrorCategory()
    {
        using namespace test;

        // The category exists, is named, and decodes packed codes rather
        // than treating them as errno values.
        BOOST_TEST(
            openssl_category().name() == std::string_view("corosio.openssl"));

        // 0x0A000086 is a packed SSL-routines error code.
        std::error_code ec(0x0A000086, openssl_category());
        std::string msg = ec.message();
        BOOST_TEST(!msg.empty());
        BOOST_TEST(msg.find("Unknown error") == std::string::npos);

        // End-to-end: a certificate-validation failure surfaces an error
        // in the OpenSSL category, not the system category.
        {
            io_context ioc;
            auto client_ctx = make_untrusted_ca_client_context();
            auto server_ctx = make_server_context();
            std::error_code client_ec;
            run_tls_test_fail(
                ioc, client_ctx, server_ctx, make_stream, make_stream,
                &client_ec);
            BOOST_TEST(client_ec);
            BOOST_TEST(client_ec.category() == openssl_category());
            BOOST_TEST(
                client_ec.message().find("Unknown error") == std::string::npos);
        }
    }

    /** Test that add_verify_path() loads CAs from a hashed directory.

        OpenSSL CApath lookups require files named by subject-name hash (as
        produced by `openssl rehash`). The test CA's subject hash is a
        constant for OpenSSL 1.0.0+ (SHA-1 over the canonical subject), so
        the filename is hardcoded here to avoid linking the test against
        libcrypto. Recompute with `openssl x509 -in ca.pem -hash -noout` if
        the test certificate changes.
    */
    void testAddVerifyPath()
    {
        using namespace test;

        // A per-process-unique directory: the cxstd variants of this test
        // run concurrently, and a shared path would let one process remove
        // the CA file while another loads it, emptying the trust store and
        // failing the handshake.
        temp_dir capath("corosio_test_capath_");
        auto const& dir = capath.path;
        auto ca_file    = dir / "d13e2296.0"; // subject hash of ca_cert_pem
        {
            std::ofstream out(ca_file, std::ios::binary);
            out << ca_cert_pem;
        }

        {
            io_context ioc;
            tls_context client_ctx;
            BOOST_TEST(!client_ctx.add_verify_path(dir.string()));
            BOOST_TEST(!client_ctx.set_verify_mode(tls_verify_mode::peer));

            auto server_ctx = make_server_context();
            run_tls_test(ioc, client_ctx, server_ctx, make_stream, make_stream);
        }
    }

    // One handshake attempt over a mocket pair against a server
    // context configured with bad material; the deferred native-context
    // build must surface the rejection from the handshake.
    bool serverHandshakeFails(tls_context const& server_ctx)
    {
        io_context ioc;
        auto [m1, m2] = must(corosio::test::make_mocket_pair(ioc));

        auto client_ctx = test::make_client_context();
        auto client     = make_stream(m1, client_ctx);
        auto server     = make_stream(m2, server_ctx);

        bool client_done = false, server_done = false;
        std::error_code client_ec, server_ec;
        auto client_hs = [&]() -> capy::task<> {
            auto [ec]   = co_await client.handshake(tls_role::client);
            client_ec   = ec;
            client_done = true;
            m1.close();
        };
        auto server_hs = [&]() -> capy::task<> {
            auto [ec]   = co_await server.handshake(tls_role::server);
            server_ec   = ec;
            server_done = true;
            m2.close();
        };
        capy::run_async(ioc.get_executor())(client_hs());
        capy::run_async(ioc.get_executor())(server_hs());
        ioc.run();

        BOOST_TEST(client_done);
        BOOST_TEST(server_done);
        return !!client_ec || !!server_ec;
    }

    void testGarbagePkcs12FailsHandshake()
    {
        tls_context ctx;
        test::require_ok(ctx.use_pkcs12("not-pkcs12-data", "password"));
        test::require_ok(ctx.set_verify_mode(tls_verify_mode::none));
        BOOST_TEST(serverHandshakeFails(ctx));
    }

    void testGarbageCaFailsHandshake()
    {
        auto ctx = test::make_server_context();
        test::require_ok(ctx.add_certificate_authority(
            "-----BEGIN JUNK-----\nnope\n-----END JUNK-----\n"));
        BOOST_TEST(serverHandshakeFails(ctx));
    }

    void testBadCipherListFailsHandshake()
    {
        auto ctx = test::make_server_context();
        test::require_ok(ctx.set_ciphersuites("NOT-A-CIPHER"));
        BOOST_TEST(serverHandshakeFails(ctx));
    }

    void testBadTls13SuitesFailsHandshake()
    {
        auto ctx = test::make_server_context();
        test::require_ok(ctx.set_ciphersuites_tls13("garbage"));
        BOOST_TEST(serverHandshakeFails(ctx));
    }

    void testBadCrlWithRevocationFailsHandshake()
    {
        auto ctx = test::make_server_context();
        test::require_ok(ctx.add_crl("not a crl"));
        ctx.set_revocation_policy(tls_revocation_policy::soft_fail);
        BOOST_TEST(serverHandshakeFails(ctx));
    }

    void testDuplicateCaTolerated()
    {
        io_context ioc;
        auto client_ctx = test::make_client_context();
        // The store already holds this CA; the duplicate must be
        // tolerated, not fail the whole context build.
        test::require_ok(
            client_ctx.add_certificate_authority(test::ca_cert_pem));
        auto server_ctx = test::make_server_context();
        test::run_tls_test(
            ioc, client_ctx, server_ctx, make_stream, make_stream);
    }

    // Transport wrapper whose writes fail on demand and whose reads
    // can turn into a clean zero-byte EOF. Drives the driver's
    // deferred-flush-error latch and the shutdown truncation check.
    struct flush_fail_stream
    {
        corosio::test::mocket* m_;
        bool fail_writes_ = false;
        bool eof_reads_   = false;
        std::error_code inject_ec_{};

        template<class MutableBufferSequence>
        capy::task<capy::results<std::size_t>> read_some(MutableBufferSequence buffers)
        {
            if (eof_reads_)
                co_return {std::error_code{}, 0};
            co_return co_await m_->read_some(buffers);
        }

        template<class ConstBufferSequence>
        capy::task<capy::results<std::size_t>> write_some(ConstBufferSequence buffers)
        {
            if (fail_writes_)
                co_return {inject_ec_, 0};
            co_return co_await m_->write_some(buffers);
        }
    };

    // Handshake a client/server pair over mockets, wrapping the client
    // transport, then hand control to `scenario`.
    template<class Wrapper, class Scenario>
    static void runWrappedSession(Wrapper& w, Scenario scenario)
    {
        io_context ioc;
        auto [m1, m2] = must(corosio::test::make_mocket_pair(ioc));
        w.m_          = &m1;

        auto client_ctx = test::make_client_context();
        auto server_ctx = test::make_server_context();
        auto client     = openssl_stream(&w, client_ctx);
        auto server     = openssl_stream(&m2, server_ctx);

        {
            auto hs_client = [&]() -> capy::task<> {
                auto [ec] = co_await client.handshake(tls_role::client);
                BOOST_TEST(!ec);
            };
            auto hs_server = [&]() -> capy::task<> {
                auto [ec] = co_await server.handshake(tls_role::server);
                BOOST_TEST(!ec);
            };
            capy::run_async(ioc.get_executor())(hs_client());
            capy::run_async(ioc.get_executor())(hs_server());
            ioc.run();
            ioc.restart();
        }
        scenario(ioc, client, server, m1, m2);
    }

    void testZeroLengthBufferInSequence()
    {
        flush_fail_stream w{};
        runWrappedSession(
            w, [](io_context& ioc, auto& client, auto& server, auto&, auto&) {
                char rx[16] = {};
                bool wrote = false, read = false;
                auto writer = [&]() -> capy::task<> {
                    std::array<capy::const_buffer, 2> bufs = {
                        capy::const_buffer("", 0),
                        capy::const_buffer("hey", 3)};
                    auto [ec, n] = co_await client.write_some(bufs);
                    wrote        = !ec && n == 3;
                };
                auto reader = [&]() -> capy::task<> {
                    std::array<capy::mutable_buffer, 2> bufs = {
                        capy::mutable_buffer(rx, 0),
                        capy::mutable_buffer(rx, sizeof(rx))};
                    auto [ec, n] = co_await server.read_some(bufs);
                    read         = !ec && n == 3;
                };
                capy::run_async(ioc.get_executor())(writer());
                capy::run_async(ioc.get_executor())(reader());
                ioc.run();
                BOOST_TEST(wrote);
                BOOST_TEST(read);
                BOOST_TEST_EQ(std::string_view(rx, 3), "hey");
            });
    }

    void testWriteFlushErrorIsLatched()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // The engine accepts the whole payload, so the failed
                // transport flush must be deferred to the next operation,
                // not conflated with this one's success.
                bool first_ok = false;
                std::error_code second_ec;
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    auto [ec, n]   = co_await client.write_some(
                        capy::const_buffer("hello", 5));
                    first_ok = !ec && n == 5;
                    auto [ec2, n2] =
                        co_await client.write_some(capy::const_buffer("x", 1));
                    std::ignore = n2;
                    second_ec   = ec2;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(first_ok);
                BOOST_TEST(
                    second_ec ==
                    std::make_error_code(std::errc::connection_reset));
            });
    }

    void testWriteFlushErrorLatchedWhenSequenceRemains()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // Only the first buffer is written, and the write treats
                // it as the whole request, so the failed flush is deferred
                // even though later buffers remain.
                bool first_ok = false;
                std::error_code second_ec;
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    std::array<capy::const_buffer, 2> bufs = {
                        capy::const_buffer("hello", 5),
                        capy::const_buffer("world", 5)};
                    auto [ec, n] = co_await client.write_some(bufs);
                    first_ok     = !ec && n == 5;
                    auto [ec2, n2] =
                        co_await client.write_some(capy::const_buffer("x", 1));
                    std::ignore = n2;
                    second_ec   = ec2;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(first_ok);
                BOOST_TEST(
                    second_ec ==
                    std::make_error_code(std::errc::connection_reset));
            });
    }

    void testWriteFlushErrorLatchedAfterEmptyLeadingBuffer()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // An empty buffer ahead of the payload carries no bytes,
                // so writing the payload consumes the whole sequence and
                // the failed flush is still deferred.
                bool first_ok = false;
                std::error_code second_ec;
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    std::array<capy::const_buffer, 2> bufs = {
                        capy::const_buffer("", 0),
                        capy::const_buffer("hello", 5)};
                    auto [ec, n] = co_await client.write_some(bufs);
                    first_ok     = !ec && n == 5;
                    auto [ec2, n2] =
                        co_await client.write_some(capy::const_buffer("x", 1));
                    std::ignore = n2;
                    second_ec   = ec2;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(first_ok);
                BOOST_TEST(
                    second_ec ==
                    std::make_error_code(std::errc::connection_reset));
            });
    }

    void testWriteFlushErrorLatchedBeforeEmptyTrailingBuffer()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // An empty buffer after the payload carries no bytes, so
                // writing the payload consumes the whole sequence and the
                // failed flush is deferred.
                bool first_ok = false;
                std::error_code second_ec;
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    std::array<capy::const_buffer, 2> bufs = {
                        capy::const_buffer("hello", 5),
                        capy::const_buffer("", 0)};
                    auto [ec, n] = co_await client.write_some(bufs);
                    first_ok     = !ec && n == 5;
                    auto [ec2, n2] =
                        co_await client.write_some(capy::const_buffer("x", 1));
                    std::ignore = n2;
                    second_ec   = ec2;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(first_ok);
                BOOST_TEST(
                    second_ec ==
                    std::make_error_code(std::errc::connection_reset));
            });
    }

    void testWriteFlushErrorLatchedPastEmptyBuffer()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // A non-empty buffer beyond an empty one is not part of
                // this write, so consuming the first buffer still defers
                // the failed flush.
                bool first_ok = false;
                std::error_code second_ec;
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    std::array<capy::const_buffer, 3> bufs = {
                        capy::const_buffer("hello", 5),
                        capy::const_buffer("", 0),
                        capy::const_buffer("x", 1)};
                    auto [ec, n] = co_await client.write_some(bufs);
                    first_ok     = !ec && n == 5;
                    auto [ec2, n2] =
                        co_await client.write_some(capy::const_buffer("x", 1));
                    std::ignore = n2;
                    second_ec   = ec2;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(first_ok);
                BOOST_TEST(
                    second_ec ==
                    std::make_error_code(std::errc::connection_reset));
            });
    }

    void testWriteFlushErrorReportedAfterPartialBuffer()
    {
        flush_fail_stream w{};
        w.inject_ec_ = std::make_error_code(std::errc::connection_reset);
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto&, auto&) {
                // Larger than one record: the engine takes only part of
                // the buffer, so the failed flush is reported with the
                // count rather than deferred.
                std::string const payload(64 * 1024, 'q');
                std::error_code ec1;
                std::size_t n1 = payload.size();
                auto writer = [&]() -> capy::task<> {
                    w.fail_writes_ = true;
                    auto [ec, n] = co_await client.write_some(
                        capy::const_buffer(payload.data(), payload.size()));
                    ec1          = ec;
                    n1           = n;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(
                    ec1 == std::make_error_code(std::errc::connection_reset));
                BOOST_TEST(n1 < payload.size());
            });
    }

    void testCorruptRecordFailsReadAndShutdown()
    {
        flush_fail_stream w{};
        runWrappedSession(
            w, [](io_context& ioc, auto& client, auto&, auto&, auto& m2) {
                // Raw junk on the transport: the engine rejects the record
                // and queues a fatal alert the driver must still flush.
                char junk[64];
                for (std::size_t i = 0; i < sizeof(junk); ++i)
                    junk[i] = static_cast<char>(0x5a ^ i);
                char rx[16];
                std::error_code rec;
                bool shut_done = false;
                auto peer      = [&]() -> capy::task<> {
                    auto [ec, n] = co_await m2.write_some(
                        capy::const_buffer(junk, sizeof(junk)));
                    std::ignore = ec;
                    std::ignore = n;
                };
                auto reader = [&]() -> capy::task<> {
                    auto [ec, n] = co_await client.read_some(
                        capy::mutable_buffer(rx, sizeof(rx)));
                    std::ignore = n;
                    rec         = ec;
                    auto [sec]  = co_await client.shutdown();
                    std::ignore = sec;
                    shut_done   = true;
                };
                capy::run_async(ioc.get_executor())(peer());
                capy::run_async(ioc.get_executor())(reader());
                ioc.run();
                BOOST_TEST(!!rec);
                BOOST_TEST(shut_done);
            });
    }

    void testOversizedWriteRoundTrips()
    {
        flush_fail_stream w{};
        runWrappedSession(
            w, [](io_context& ioc, auto& client, auto& server, auto&, auto&) {
                // Larger than the engine's staging capacity: the driver
                // must flush and retry until the payload is accepted.
                std::string const payload(64 * 1024, 'q');
                std::string rx;
                bool wrote = false, read = false;
                auto writer = [&]() -> capy::task<> {
                    auto [ec, n] = co_await capy::write(
                        client,
                        capy::const_buffer(payload.data(), payload.size()));
                    wrote = !ec && n == payload.size();
                };
                auto reader = [&]() -> capy::task<> {
                    rx.resize(payload.size());
                    auto [ec, n] = co_await capy::read(
                        server, capy::mutable_buffer(rx.data(), rx.size()));
                    read = !ec && n == rx.size();
                };
                capy::run_async(ioc.get_executor())(writer());
                capy::run_async(ioc.get_executor())(reader());
                ioc.run();
                BOOST_TEST(wrote);
                BOOST_TEST(read);
                BOOST_TEST(rx == payload);
            });
    }

    void testShutdownOnDeadTransportReportsTruncation()
    {
        flush_fail_stream w{};
        runWrappedSession(
            w, [&w](io_context& ioc, auto& client, auto&, auto& m1, auto& m2) {
                // The peer vanishes without a close_notify: the transport
                // reads clean EOF, and the driver must report the
                // truncation on shutdown rather than a clean close.
                w.eof_reads_ = true;
                std::ignore  = m1;
                std::ignore  = m2;
                std::error_code sec;
                bool done    = false;
                auto shutter = [&]() -> capy::task<> {
                    auto [ec] = co_await client.shutdown();
                    sec       = ec;
                    done      = true;
                };
                capy::run_async(ioc.get_executor())(shutter());
                ioc.run();
                BOOST_TEST(done);
                BOOST_TEST(!!sec);
            });
    }

    void testEofWithDataDeliveredToReadAndShutdown()
    {
        using namespace test;

        // 1. read_some: transport returns {eof, n} containing the final
        //    TLS application-data record + close_notify.
        {
            eof_with_data_stream ewd{};
            runWrappedSession(
                ewd,
                [&ewd](io_context& ioc, auto& client, auto& server, auto& m1,
                       auto& m2) {
                    std::string const msg = "final payload";
                    std::string received;
                    std::error_code read1_ec;
                    std::error_code read2_ec;

                    auto server_task = [&]() -> capy::task<> {
                        // Drain post-handshake NewSessionTicket records first.
                        auto [pec, pn] = co_await capy::write(
                            server, capy::const_buffer("!", 1));
                        BOOST_TEST(!pec);
                        BOOST_TEST_EQ(pn, 1u);
                        std::ignore = co_await delay(std::chrono::milliseconds(10));
                        auto [wec, wn] = co_await capy::write(
                            server,
                            capy::const_buffer(msg.data(), msg.size()));
                        BOOST_TEST(!wec);
                        BOOST_TEST_EQ(wn, msg.size());
                        std::ignore = co_await server.shutdown();
                    };
                    auto client_task = [&]() -> capy::task<> {
                        char pre = 0;
                        auto [pec, pn] = co_await client.read_some(
                            capy::mutable_buffer(&pre, 1));
                        BOOST_TEST(!pec);
                        BOOST_TEST_EQ(pn, 1u);
                        // Let server flush both the data record and close_notify.
                        std::ignore =
                            co_await delay(std::chrono::milliseconds(30));
                        ewd.inject_eof_ = true;
                        char buf[64]{};
                        auto [ec1, n1] = co_await client.read_some(
                            capy::mutable_buffer(buf, sizeof(buf)));
                        read1_ec = ec1;
                        received.assign(buf, n1);
                        if (!ec1)
                        {
                            auto [ec2, n2] = co_await client.read_some(
                                capy::mutable_buffer(buf, sizeof(buf)));
                            std::ignore = n2;
                            read2_ec    = ec2;
                        }
                        m1.close();
                        m2.close();
                    };
                    capy::run_async(ioc.get_executor())(server_task());
                    capy::run_async(ioc.get_executor())(client_task());
                    ioc.run();

                    BOOST_TEST(!read1_ec);
                    BOOST_TEST_EQ(received, msg);
                    BOOST_TEST(read2_ec == capy::error::eof);
                });
        }

        // 2. shutdown: transport returns {eof, n} containing peer's
        //    close_notify record.
        {
            eof_with_data_stream ewd{};
            runWrappedSession(
                ewd,
                [&ewd](io_context& ioc, auto& client, auto& server, auto& m1,
                       auto& m2) {
                    std::error_code client_sec;
                    std::error_code server_sec;
                    ewd.inject_eof_ = true;

                    auto server_task = [&]() -> capy::task<> {
                        auto [ec]  = co_await server.shutdown();
                        server_sec = ec;
                    };
                    auto client_task = [&]() -> capy::task<> {
                        auto [ec]  = co_await client.shutdown();
                        client_sec = ec;
                    };
                    capy::run_async(ioc.get_executor())(server_task());
                    capy::run_async(ioc.get_executor())(client_task());
                    ioc.run();

                    BOOST_TEST(!client_sec);
                    BOOST_TEST(!server_sec);
                    m1.close();
                    m2.close();
                });
        }
    }

    struct zero_write_stream
    {
        corosio::test::mocket* m_ = nullptr;
        bool return_zero_         = false;

        template<class MutableBufferSequence>
        capy::task<capy::results<std::size_t>>
        read_some(MutableBufferSequence buffers)
        {
            co_return co_await m_->read_some(buffers);
        }

        template<class ConstBufferSequence>
        capy::task<capy::results<std::size_t>>
        write_some(ConstBufferSequence buffers)
        {
            if (return_zero_)
                co_return {std::error_code{}, 0};
            co_return co_await m_->write_some(buffers);
        }
    };

    void testZeroByteWriteSomeFailsCleanly()
    {
        zero_write_stream zws{};
        runWrappedSession(
            zws,
            [&zws](io_context& ioc, auto& client, auto&, auto& m1, auto& m2) {
                zws.return_zero_ = true;
                std::error_code wec;
                bool done = false;
                auto writer = [&]() -> capy::task<> {
                    // First write buffers the flush error because the
                    // payload fits in one record; second write surfaces it.
                    auto [ec1, n1] = co_await client.write_some(
                        capy::const_buffer("hello", 5));
                    std::ignore = n1;
                    if (ec1)
                        wec = ec1;
                    else
                    {
                        auto [ec2, n2] = co_await client.write_some(
                            capy::const_buffer("x", 1));
                        std::ignore = n2;
                        wec         = ec2;
                    }
                    done = true;
                };
                capy::run_async(ioc.get_executor())(writer());
                ioc.run();
                BOOST_TEST(done);
                BOOST_TEST(wec == std::errc::no_buffer_space);
                m1.close();
                m2.close();
            });
    }

    void run()
    {
        test::testIoBeforeHandshake(make_stream);
        test::testDestroyWithPendingRead(make_stream, false);
        test::testDestroyWithPendingRead(make_stream, true);
        test::testMoveWithPendingRead(make_stream);
        test::testDestroyWithPartialWriteInFlight(make_stream);
        test::testDestroyTypeErasedOwnerWithPendingRead(make_stream);
        test::testHandshakeFuse(make_stream);
        test::testReadWriteFuse(make_stream);
        test::testShutdownFuse(make_stream);
        test::testSuccessCases(make_stream, all_modes);
        test::testFailureCases(make_stream);
        test::testTlsShutdown(make_stream, cert_modes);
        test::testStreamTruncated(make_stream, cert_modes);
        test::testStopTokenCancellation(make_stream);
        test::testShutdownCancel(make_stream);
        test::testSocketErrorPropagation(make_stream);
        test::testCertificateValidation(make_stream);
        test::testCaBundle(make_stream);
        test::testSni(make_stream);
        test::testSniCallback(make_stream);
        test::testHostnamePersistence(make_stream);
        test::testHostnameRedirect(make_stream);
        test::testHostnameClear(make_stream);
        test::testFullDuplex(make_stream);
        test::testFullDuplexBulk(make_stream);
        test::testRecordBoundaryTransfer(make_stream);
        test::testBufferSequences(make_stream);
        test::testShutdownOverRead(make_stream);
        test::testShutdownSimultaneousClose(make_stream);
        test::testShutdownWithUnreadRecordAhead(make_stream);
        test::testUnawaitedReadOutlivesContext(make_stream);
        test::testUnawaitedReadOutlivesUnwoundOwner(make_stream);
        test::testCancelPendingRead(make_stream, true);
        test::testCancelPendingRead(make_stream, false);
#ifdef BOOST_COROSIO_HAS_WOLFSSL
        test::testDestroyNestedOwnerWithPendingRead<openssl_stream, wolfssl_stream>();
#endif
        test::testPartialReadWithError(make_stream);
        test::testCancelParkedReader(make_stream);
        test::testFullDuplexMtStrand(make_stream);
        test::testDeferredFlushError(make_stream);
        test::testTlsLifecycleEdges(make_stream);
        test::testShutdownTruncation(make_stream);
        test::testHostnameRetryAfterFailure(make_stream);
        test::testHostnameIpLiteral(make_stream, /*ip_supported=*/true);
        test::testHostnameEmbeddedNul(make_stream);
        test::testAlpnAccessorEmpty(make_stream);
        test::testAlpn(make_stream, /*alpn_supported=*/true);
        test::testAlpnNoOverlap(make_stream, /*alpn_supported=*/true);
        test::testProtocolVersion(make_stream);
        test::testCiphersuitesTls13(
            make_stream, "TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384");
        test::testPkcs12(make_stream);
        test::testPkcs12Chain(make_stream);
        test::testCertificateChain(make_stream);
        test::testDefaultVerifyPaths(make_stream);
        test::testCrlRevocation(make_stream, /*crl_supported=*/true);
        test::testVerifyCallback(make_stream);
        test::testVerifyCallbackOnSuccess(make_stream);
        test::testMtls(make_stream);
        test::testMoveSemantics(make_stream);
        test::testAbruptClose(make_stream);
        test::testEncryptedKey(make_stream);
        test::testInvalidContextHandshake(make_stream);
        testGarbagePkcs12FailsHandshake();
        testGarbageCaFailsHandshake();
        testBadCipherListFailsHandshake();
        testBadTls13SuitesFailsHandshake();
        testBadCrlWithRevocationFailsHandshake();
        testDuplicateCaTolerated();
        testZeroLengthBufferInSequence();
        testWriteFlushErrorIsLatched();
        testWriteFlushErrorLatchedWhenSequenceRemains();
        testWriteFlushErrorLatchedAfterEmptyLeadingBuffer();
        testWriteFlushErrorLatchedBeforeEmptyTrailingBuffer();
        testWriteFlushErrorLatchedPastEmptyBuffer();
        testWriteFlushErrorReportedAfterPartialBuffer();
        testCorruptRecordFailsReadAndShutdown();
        testOversizedWriteRoundTrips();
        testShutdownOnDeadTransportReportsTruncation();
        testEofWithDataDeliveredToReadAndShutdown();
        testZeroByteWriteSomeFailsCleanly();

        test::testReset(make_stream, cert_modes);
        test::testResetViaHandshake(make_stream, cert_modes);
        test::testResetFuse(make_stream);

        testErrorCategory();
        testAddVerifyPath();
        testName();
        testNextLayer();
    }
};

TEST_SUITE(openssl_stream_test, "boost.corosio.openssl_stream");

} // namespace boost::corosio

#endif
