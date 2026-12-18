//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Plan: c:\Users\Vinnie\.cursor\plans\tls_stream_tests_83c24f98.plan.md

// Cross-Implementation Notes
// --------------------------
// - Anonymous ciphers skipped: cipher string syntax differs between impls
// - TLS shutdown skipped: close_notify handling differs (see block comment below)
// - Failure tests disabled: socket.cancel() doesn't unblock TLS handshake
// - To enable failure tests: need TLS-aware cancellation that both impls respect

#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/wolfssl_stream.hpp>

#include "test_utils.hpp"
#include "test_suite.hpp"
#include <iostream>
#include <tuple>

/*  Cross-Implementation TLS Tests
    ================================
    These tests verify TLS interoperability between OpenSSL and WolfSSL.

    Certificate Validation Behavior
    -------------------------------
    tls_context stores certificate data as raw bytes without validation.
    The backend (OpenSSL/WolfSSL) parses certificates at stream construction.
    Invalid certificates are silently ignored (stream has no cert).
    Certificate trust verification happens at the RECEIVING peer during handshake.

    TLS Shutdown Interoperability
    -----------------------------
    TLS shutdown has documented interoperability issues between implementations.
    The close_notify protocol requires bidirectional exchange, but implementations
    handle this inconsistently:

      - WolfSSL's wolfSSL_shutdown() does bidirectional shutdown by default
      - OpenSSL's SSL_shutdown() requires two calls (send, then receive)
      - Some implementations block waiting for peer's close_notify; others don't
      - Strict implementations treat missing close_notify as truncation attack

    Cross-impl tests skip TLS shutdown to avoid these friction points. This
    matches real-world practice where applications often:
      - Just close the socket (HTTP/1.0 "connection: close" style)
      - Use application-layer signaling (HTTP/2 GOAWAY, gRPC graceful close)
      - Accept SSL_ERROR_ZERO_RETURN as success

    Handshake and data transfer prove interoperability; shutdown is orthogonal.

    Testing Methodology
    -------------------
    Success cases (run_tls_test_no_shutdown):
      - Shared context (both endpoints use same cert/CA)
      - Separate contexts (server cert + client trusts CA)
      - Anonymous ciphers skipped: syntax differs between implementations

    Failure cases (run_tls_test_fail):
      - Peer requires verification, other side has no cert
      - Peer requires verification, other side has cert from untrusted CA

    All combinations tested: OpenSSL client <-> WolfSSL server and vice versa.
*/

namespace boost::corosio {

struct cross_ssl_stream_test
{
#if defined(BOOST_COROSIO_HAS_OPENSSL) && defined(BOOST_COROSIO_HAS_WOLFSSL)
    static auto make_openssl(io_stream& s, tls_context ctx)
    {
        return openssl_stream(&s, ctx);
    }

    static auto make_wolfssl(io_stream& s, tls_context ctx)
    {
        return wolfssl_stream(&s, ctx);
    }

    void testCrossImplSuccess()
    {
        using namespace test;

        // Skip anon mode for cross-impl: anonymous cipher syntax differs between
        // OpenSSL and WolfSSL, and WolfSSL may not have anon ciphers compiled in.
        // Certificate-based modes test the important interop scenarios.
        for (auto mode :
             {context_mode::shared_cert, context_mode::separate_cert})
        {
            io_context ioc;
            auto [client_ctx, server_ctx] = make_contexts(mode);

            // OpenSSL client -> WolfSSL server
            run_tls_test_no_shutdown(
                ioc, client_ctx, server_ctx, make_openssl, make_wolfssl);
            ioc.restart();

            // WolfSSL client -> OpenSSL server
            run_tls_test_no_shutdown(
                ioc, client_ctx, server_ctx, make_wolfssl, make_openssl);
        }
    }

    // OCSP stapling across backends. The WolfSSL roles are build-gated;
    // the WolfSSL suite covers the fail-closed paths. On a build whose
    // server cannot staple, only the OpenSSL server shows a WolfSSL
    // client real staples, so that direction runs the full list.
    void testCrossImplOcspStapling()
    {
        using namespace test;

        std::string_view const good = as_bytes(ocsp_good_response);
        std::string_view const chain_good =
            as_bytes(ocsp_chain_good_response);

        if (wolfssl_supports_ocsp(tls_role::client))
        {
            for (auto v : {tls_version::tls_1_2, tls_version::tls_1_3})
            {
                io_context ioc;
                run_tls_test_no_shutdown(
                    ioc, make_stapling_client_context(v),
                    make_stapling_server_context(good), make_wolfssl,
                    make_openssl);
                // The OpenSSL server staples the leaf's status only.
                run_tls_test_no_shutdown(
                    ioc, make_stapling_client_context(v),
                    make_chain_stapling_server_context(chain_good),
                    make_wolfssl, make_openssl);
                run_bad_staple_tests(v, make_wolfssl, make_openssl);
            }
        }

        // TLS 1.3 only: an OpenSSL client refuses TLS 1.2 with CMake
        // builds of WolfSSL 5.9, which send no renegotiation_info.
        if (wolfssl_supports_ocsp(tls_role::server))
        {
            {
                io_context ioc;
                run_tls_test_no_shutdown(
                    ioc, make_stapling_client_context(tls_version::tls_1_3),
                    make_stapling_server_context(good), make_openssl,
                    make_wolfssl);
            }
            {
                io_context ioc;
                run_tls_test_fail(
                    ioc, make_stapling_client_context(tls_version::tls_1_3),
                    make_stapling_server_context(
                        as_bytes(ocsp_revoked_response)),
                    make_openssl, make_wolfssl);
            }
            {
                io_context ioc;
                run_tls_test_no_shutdown(
                    ioc, make_stapling_client_context(tls_version::tls_1_3),
                    make_chain_stapling_server_context(chain_good),
                    make_openssl, make_wolfssl);
            }
        }
    }

    void testCrossImplFailure()
    {
        using namespace test;

        io_context ioc;

        // OpenSSL client trusts wrong CA, WolfSSL server has cert
        {
            auto client_ctx = make_wrong_ca_context();
            auto server_ctx = make_server_context();
            run_tls_test_fail(
                ioc, client_ctx, server_ctx, make_openssl, make_wolfssl);
            ioc.restart();
        }

        // WolfSSL client trusts wrong CA, OpenSSL server has cert
        {
            auto client_ctx = make_wrong_ca_context();
            auto server_ctx = make_server_context();
            run_tls_test_fail(
                ioc, client_ctx, server_ctx, make_wolfssl, make_openssl);
            ioc.restart();
        }

        // OpenSSL client verifies, WolfSSL server has no cert
        {
            auto client_ctx = make_client_context();
            auto server_ctx = make_anon_context();
            std::ignore     = server_ctx.set_ciphersuites("");
            run_tls_test_fail(
                ioc, client_ctx, server_ctx, make_openssl, make_wolfssl);
            ioc.restart();
        }

        // WolfSSL client verifies, OpenSSL server has no cert
        {
            auto client_ctx = make_client_context();
            auto server_ctx = make_anon_context();
            std::ignore     = server_ctx.set_ciphersuites("");
            run_tls_test_fail(
                ioc, client_ctx, server_ctx, make_wolfssl, make_openssl);
        }
    }
#endif

    void run()
    {
#if defined(BOOST_COROSIO_HAS_OPENSSL) && defined(BOOST_COROSIO_HAS_WOLFSSL)
        testCrossImplSuccess();
        testCrossImplOcspStapling();
        // Failure tests disabled: cancelling the underlying socket doesn't
        // propagate to TLS handshake operations - they have their own async
        // state machines that don't respond to socket cancellation. When one
        // side fails verification, the other side's handshake hangs forever.
        // Certificate verification failures are tested in same-implementation
        // tests where this issue doesn't occur.
        // testCrossImplFailure();
#else
#if !defined(BOOST_COROSIO_HAS_OPENSSL)
        std::cerr << "cross_ssl_stream tests SKIPPED: OpenSSL not found\n";
#endif
#if !defined(BOOST_COROSIO_HAS_WOLFSSL)
        std::cerr << "cross_ssl_stream tests SKIPPED: WolfSSL not found\n";
#endif
#endif
    }
};

TEST_SUITE(cross_ssl_stream_test, "boost.corosio.cross_ssl_stream");

} // namespace boost::corosio
