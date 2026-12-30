//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Examples demonstrating tls_context API usage patterns.
//
// The configuration setters return a std::error_code rather than throwing.
// These examples use the small must() helper to turn a failure into an
// exception where that keeps the example terse; load_checked() and
// load_mixed() below show the explicit error_code style instead.

#include <boost/corosio/tls_context.hpp>

#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace corosio = boost::corosio;

// tag::must[]
// Throw std::system_error if an operation reported a failure.
static void
must(std::error_code ec)
{
    if (ec)
        throw std::system_error(ec);
}
// end::must[]

//
// HTTPS Client Context
//

// tag::https_client[]
// Basic HTTPS client that trusts system CAs
corosio::tls_context
make_https_client()
{
    corosio::tls_context ctx;

    // Use system trust store for public websites
    must(ctx.set_default_verify_paths());

    // Verify the server certificate
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    // Modern TLS only
    must(ctx.set_min_protocol_version(corosio::tls_version::tls_1_2));

    return ctx;
}
// end::https_client[]

// HTTPS client with pinned CA (don't trust system store)
corosio::tls_context
make_pinned_ca_client(std::string_view ca_pem)
{
    corosio::tls_context ctx;

    // Only trust this specific CA
    must(ctx.add_certificate_authority(ca_pem));

    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

// HTTP/2 client with ALPN
corosio::tls_context
make_http2_client()
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    // Prefer HTTP/2, fall back to HTTP/1.1
    must(ctx.set_alpn({"h2", "http/1.1"}));

    return ctx;
}

//
// TLS Server Context
//

// tag::basic_server[]
// Basic TLS server (no client verification)
corosio::tls_context
make_basic_server()
{
    corosio::tls_context ctx;

    // Load certificate chain and private key
    must(ctx.use_certificate_chain_file("server-fullchain.pem"));
    must(ctx.use_private_key_file("server.key", corosio::tls_file_format::pem));

    // Don't verify clients (no mTLS)
    must(ctx.set_verify_mode(corosio::tls_verify_mode::none));

    return ctx;
}
// end::basic_server[]

// mTLS server (requires client certificates)
corosio::tls_context
make_mtls_server()
{
    corosio::tls_context ctx;

    // Server credentials
    must(ctx.use_certificate_chain_file("server-fullchain.pem"));
    must(ctx.use_private_key_file("server.key", corosio::tls_file_format::pem));

    // Trust this CA for client certificates
    must(ctx.load_verify_file("client-ca.crt"));

    // Require clients to present a valid certificate
    must(ctx.set_verify_mode(corosio::tls_verify_mode::require_peer));

    return ctx;
}

// Server with PKCS#12 credentials
corosio::tls_context
make_server_from_pfx()
{
    corosio::tls_context ctx;

    // Load all credentials from a single file
    must(ctx.use_pkcs12_file("server.pfx", "bundle-password"));

    must(ctx.set_verify_mode(corosio::tls_verify_mode::none));

    return ctx;
}

// Server with encrypted private key
corosio::tls_context
make_server_encrypted_key()
{
    corosio::tls_context ctx;

    // Set password callback before loading encrypted key
    ctx.set_password_callback(
        []([[maybe_unused]] std::size_t max_len,
           [[maybe_unused]] corosio::tls_password_purpose purpose) {
            // Read from environment or secret manager
            char const* pw = std::getenv("TLS_KEY_PASSWORD");
            return std::string(pw ? pw : "");
        });

    must(ctx.use_certificate_chain_file("server.crt"));
    must(ctx.use_private_key_file(
        "server-encrypted.key", corosio::tls_file_format::pem));

    return ctx;
}

//
// mTLS Client Context
//

// tag::mtls_client[]
// Client with client certificate for mTLS
corosio::tls_context
make_mtls_client()
{
    corosio::tls_context ctx;

    // Client credentials for mTLS
    must(ctx.use_certificate_file("client.crt", corosio::tls_file_format::pem));
    must(ctx.use_private_key_file("client.key", corosio::tls_file_format::pem));

    // Trust specific CA for server verification
    must(ctx.load_verify_file("server-ca.crt"));
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}
// end::mtls_client[]

//
// Protocol Version Configuration
//

// TLS 1.3 only
corosio::tls_context
make_tls13_only()
{
    corosio::tls_context ctx;

    must(ctx.set_min_protocol_version(corosio::tls_version::tls_1_3));
    must(ctx.set_max_protocol_version(corosio::tls_version::tls_1_3));

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

// Allow TLS 1.2+ (default behavior made explicit)
corosio::tls_context
make_tls12_plus()
{
    corosio::tls_context ctx;

    must(ctx.set_min_protocol_version(corosio::tls_version::tls_1_2));
    // No max = allow newest

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

//
// Cipher Suite Configuration
//

// High-security cipher configuration
corosio::tls_context
make_high_security()
{
    corosio::tls_context ctx;

    // Only ECDHE key exchange with AESGCM or ChaCha20
    must(ctx.set_ciphersuites("ECDHE+AESGCM:ECDHE+CHACHA20"));

    // TLS 1.3 only
    must(ctx.set_min_protocol_version(corosio::tls_version::tls_1_3));

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

//
// Revocation Checking
//

// Client with CRL checking
corosio::tls_context
make_client_with_crl(std::string_view crl_path)
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.add_crl_file(crl_path));

    // Fail if certificate is revoked, allow if status unknown
    ctx.set_revocation_policy(corosio::tls_revocation_policy::soft_fail);

    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

// Client requiring a stapled OCSP response
corosio::tls_context
make_client_require_ocsp()
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    // Fail unless the server staples a valid response saying its
    // certificate is good
    ctx.set_require_ocsp_staple(true);

    return ctx;
}

// Server stapling a pre-fetched OCSP response (DER)
corosio::tls_context
make_server_with_ocsp(std::string_view ocsp_response)
{
    corosio::tls_context ctx;

    must(ctx.use_certificate_chain_file("server.crt"));
    must(ctx.use_private_key_file("server.key", corosio::tls_file_format::pem));

    // Sent to each client that asks; refresh it before it expires
    must(ctx.set_ocsp_staple(ocsp_response));

    return ctx;
}

// Strict revocation checking
corosio::tls_context
make_hardened_client()
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    // Fail if revocation status cannot be determined
    ctx.set_revocation_policy(corosio::tls_revocation_policy::hard_fail);

    return ctx;
}

//
// Custom Verification
//

// Client that pins a specific certificate via a verification callback.
// The pin is copied: the callback lives as long as the context, longer
// than whatever buffer the caller read the pin into.
corosio::tls_context
make_client_custom_verify(std::span<unsigned char const> pin)
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    ctx.set_verify_callback(
        [pin = std::vector<unsigned char>(pin.begin(), pin.end())](
            bool preverified, corosio::verify_context& verify_ctx) -> bool {
            // Require the chain to verify normally first.
            if (!preverified)
                return false;

            // The pin names the server's own certificate; the callback
            // also runs for each CA above it.
            if (verify_ctx.depth() != 0)
                return true;

            // Accept only if the certificate's DER matches. The DER bytes
            // are available portably across backends via certificate();
            // the raw X509_STORE_CTX* is also reachable through
            // verify_ctx.native_handle() for backend-specific use.
            auto der = verify_ctx.certificate();
            return std::vector<unsigned char>(der.begin(), der.end()) == pin;
        });

    return ctx;
}

// Verify depth limit
corosio::tls_context
make_client_limited_depth()
{
    corosio::tls_context ctx;

    must(ctx.set_default_verify_paths());
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    // Allow at most 2 intermediate certificates
    must(ctx.set_verify_depth(2));

    return ctx;
}

//
// Loading from Memory
//

// Load all credentials from memory buffers
corosio::tls_context
make_from_memory(
    std::string_view cert_pem,
    std::string_view key_pem,
    std::string_view ca_pem)
{
    corosio::tls_context ctx;

    // From vault/secret manager
    must(ctx.use_certificate_chain(cert_pem));
    must(ctx.use_private_key(key_pem, corosio::tls_file_format::pem));
    must(ctx.add_certificate_authority(ca_pem));

    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

// Load PKCS#12 from memory
corosio::tls_context
make_from_pkcs12_memory(
    std::string_view pkcs12_data, std::string_view passphrase)
{
    corosio::tls_context ctx;

    must(ctx.use_pkcs12(pkcs12_data, passphrase));
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));

    return ctx;
}

//
// DER Format
//

// Load DER-encoded certificate and key
corosio::tls_context
make_from_der()
{
    corosio::tls_context ctx;

    must(ctx.use_certificate_file("server.der", corosio::tls_file_format::der));
    must(ctx.use_private_key_file(
        "server.key.der", corosio::tls_file_format::der));

    return ctx;
}

//
// Shared Context
//

// Demonstrate shared ownership
void
demonstrate_sharing()
{
    // Create a context
    corosio::tls_context original;
    must(original.set_default_verify_paths());
    must(original.set_verify_mode(corosio::tls_verify_mode::peer));

    // Share via copy - both point to same underlying state
    [[maybe_unused]] corosio::tls_context copy1 = original;
    [[maybe_unused]] corosio::tls_context copy2 = original;

    // Changes to copy1 affect copy2 and original
    // (they all share the same impl)

    // Move transfers ownership
    [[maybe_unused]] corosio::tls_context moved = std::move(original);
    // original is now empty
}

//
// Error Handling Patterns
//

// Throw on error (simple code, let exceptions propagate)
void
load_throwing()
{
    corosio::tls_context ctx;

    must(ctx.use_certificate_chain_file("cert.pem")); // throws on error
    must(ctx.use_private_key_file("key.pem", corosio::tls_file_format::pem));
    must(ctx.set_default_verify_paths());
}

// Check errors explicitly
bool
load_checked(corosio::tls_context& ctx, std::string& error_msg)
{
    if (auto ec = ctx.use_certificate_chain_file("cert.pem"); ec)
    {
        error_msg = "Certificate: " + ec.message();
        return false;
    }

    if (auto ec =
            ctx.use_private_key_file("key.pem", corosio::tls_file_format::pem);
        ec)
    {
        error_msg = "Key: " + ec.message();
        return false;
    }

    if (auto ec = ctx.set_default_verify_paths(); ec)
    {
        error_msg = "CA store: " + ec.message();
        return false;
    }

    return true;
}

// Mixed approach - throw for programmer errors, check for runtime errors
void
load_mixed()
{
    corosio::tls_context ctx;

    // File loading might fail at runtime
    if (auto ec = ctx.use_certificate_chain_file("cert.pem"); ec)
    {
        // Handle missing file gracefully
        std::cerr << "Certificate not found: " << ec.message() << "\n";
        return;
    }

    // Protocol settings won't fail if arguments are valid
    must(ctx.set_min_protocol_version(corosio::tls_version::tls_1_2));
    must(ctx.set_verify_mode(corosio::tls_verify_mode::peer));
}

//
// Main
//

int
main()
{
    // These examples demonstrate API ergonomics
    try
    {
        [[maybe_unused]] auto https  = make_https_client();
        [[maybe_unused]] auto server = make_basic_server();
        [[maybe_unused]] auto mtls   = make_mtls_server();
    }
    catch (std::exception const& e)
    {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
