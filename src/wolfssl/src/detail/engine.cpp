//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "engine.hpp"

// wolfssl_category and the capability queries are declared alongside
// the public stream class
#include <boost/corosio/wolfssl_stream.hpp>
#include <boost/capy/error.hpp>

// Internal context implementation
#include "src/tls/detail/context_impl.hpp"

// WolfSSL options must precede every other WolfSSL header so feature
// macros match the linked library.
#include <wolfssl/options.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/pkcs12.h>

// wolfSSL_CertManagerUnloadIntermediateCerts, which keeps CAs a peer sent
// from being trusted by later sessions, first appeared in 5.7.0.
#if LIBWOLFSSL_VERSION_HEX < 0x05007000
#error "corosio's WolfSSL backend requires WolfSSL 5.7.0 or later"
#endif

// CRL checking. The soft-fail policy needs wolfSSL_CTX_SetCRL_ErrorCb,
// which first appeared in 5.7.4.
#if defined(HAVE_CRL) && LIBWOLFSSL_VERSION_HEX >= 0x05007004
#define BOOST_COROSIO_WOLFSSL_CRL
#endif

// OCSP stapling, per role. A client checks a staple through the
// stapling certificate manager with must-staple, which 5.7.0 does not
// enforce for a cipher suite without a ServerKeyExchange message. Some
// build options drop the check of who signed a staple, so that a revoked
// certificate could vouch for itself, or of whether it is current: a
// client cannot rely on such a build. Before 5.8.0, the original ASN.1
// parser also lets a wrong signer pass. A server hands WolfSSL the
// configured response from a status callback, which works without
// OPENSSL_ALL only from 5.8.4 on.
#if defined(HAVE_OCSP) && defined(HAVE_CERTIFICATE_STATUS_REQUEST) && \
    !defined(NO_WOLFSSL_CLIENT) && LIBWOLFSSL_VERSION_HEX >= 0x05007002 && \
    !defined(WOLFSSL_NO_OCSP_ISSUER_CHECK) && \
    !defined(WOLFSSL_NO_OCSP_DATE_CHECK) && !defined(NO_ASN_TIME_CHECK) && \
    (defined(WOLFSSL_ASN_TEMPLATE) || LIBWOLFSSL_VERSION_HEX >= 0x05008000)
#define BOOST_COROSIO_WOLFSSL_OCSP_CLIENT
#endif
#if defined(HAVE_OCSP) && defined(HAVE_CERTIFICATE_STATUS_REQUEST) && \
    !defined(NO_WOLFSSL_SERVER) && LIBWOLFSSL_VERSION_HEX >= 0x05008004
#define BOOST_COROSIO_WOLFSSL_OCSP_SERVER
#endif

// Whether WolfSSL leaves the system trust anchors to Apple's own
// validation instead of loading them: always off macOS, by choice on it.
#if defined(__APPLE__) && defined(WOLFSSL_SYS_CA_CERTS)
#include <TargetConditionals.h>
#if defined(WOLFSSL_APPLE_NATIVE_CERT_VALIDATION) || !TARGET_OS_OSX
#define BOOST_COROSIO_WOLFSSL_APPLE_NATIVE_TRUST
#endif
#endif

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <tuple>
#include <vector>

namespace boost::corosio {

namespace {

// Large enough to hold the largest possible TLS record.
constexpr std::size_t staging_size = std::size_t{17} * 1024;

// Maximum plaintext bytes in a single TLS record (RFC 5246 / RFC 8446).
constexpr std::size_t max_record_plaintext = std::size_t{16} * 1024;

// The most input held back until a server's certificates and its staple
// are both there; see engine::readable_input.
constexpr std::size_t max_held_input = std::size_t{128} * 1024;

// The most CA certificates that WolfSSL can send along with a staple.
// Before 5.9.2, over TLS 1.3, it writes past its arrays for more; since
// then it fails the handshake.
#if defined(MAX_CHAIN_DEPTH)
constexpr std::size_t max_stapled_cas = MAX_CHAIN_DEPTH;
#else
constexpr std::size_t max_stapled_cas = 9; // WolfSSL's own default
#endif

inline bool
is_zero_return_error(int err) noexcept
{
    return err == WOLFSSL_ERROR_ZERO_RETURN;
}

class wolfssl_category_impl final : public std::error_category
{
    char const* name() const noexcept override
    {
        return "corosio.wolfssl";
    }

    std::string message(int value) const override
    {
        char buf[WOLFSSL_MAX_ERROR_SZ];
        wolfSSL_ERR_error_string_n(
            static_cast<unsigned long>(value), buf, sizeof(buf));
        return buf;
    }
};

} // namespace

std::error_category const&
wolfssl_category() noexcept
{
    static wolfssl_category_impl instance;
    return instance;
}

bool
wolfssl_supports_verify_callback() noexcept
{
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
    return true;
#else
    return false;
#endif
}

bool
wolfssl_supports_alpn() noexcept
{
#if defined(HAVE_ALPN)
    return true;
#else
    return false;
#endif
}

bool
wolfssl_supports_crl() noexcept
{
#if defined(BOOST_COROSIO_WOLFSSL_CRL)
    return true;
#else
    return false;
#endif
}

bool
wolfssl_supports_ocsp(tls_role role) noexcept
{
    // The version checks in this file are those of the headers. Releases
    // share an soname, such as 5.8.2 with 5.8.4, so an older library may
    // be loaded, with the defects that the checks rule out.
    if (wolfSSL_lib_version_hex() < LIBWOLFSSL_VERSION_HEX)
        return false;
#if defined(BOOST_COROSIO_WOLFSSL_OCSP_CLIENT)
    if (role == tls_role::client)
        return true;
#endif
#if defined(BOOST_COROSIO_WOLFSSL_OCSP_SERVER)
    if (role == tls_role::server)
        return true;
#endif
    (void)role;
    return false;
}

bool
wolfssl_supports_ip_alt_name() noexcept
{
#if defined(OPENSSL_EXTRA) && defined(WOLFSSL_IP_ALT_NAME)
    return true;
#else
    return false;
#endif
}

//
// Native context caching
//

namespace detail {

// SNI callback invoked by WolfSSL during handshake (server-side)
// Returns SNICbReturn enum: 0 = OK, fatal_return (2) = abort
static int
wolfssl_sni_callback(WOLFSSL* ssl, int* /* alert */, void* arg)
{
    void* sni_data = nullptr;
    unsigned short sni_len =
        wolfSSL_SNI_GetRequest(ssl, WOLFSSL_SNI_HOST_NAME, &sni_data);
    if (!sni_data || sni_len == 0)
        return 0; // No SNI sent, continue

    std::string_view servername(static_cast<char const*>(sni_data), sni_len);

    auto* cd = static_cast<tls_context_data const*>(arg);
    if (cd && cd->servername_callback)
    {
        if (!cd->servername_callback(servername))
            return fatal_return; // Callback rejected hostname
    }

    return 0; // Accept
}

#if defined(BOOST_COROSIO_WOLFSSL_OCSP_SERVER)
// Status callback for a server that staples: hands WolfSSL a copy of the
// configured response, which it frees with the session.
static int
wolfssl_ocsp_status_callback(WOLFSSL* ssl, void* arg)
{
    std::string const& staple =
        static_cast<tls_context_data const*>(arg)->ocsp_staple;
    auto* copy = static_cast<unsigned char*>(
        XMALLOC(staple.size(), nullptr, DYNAMIC_TYPE_TMP_BUFFER));
    if (!copy)
        return WOLFSSL_OCSP_STATUS_CB_ALERT_FATAL;
    std::memcpy(copy, staple.data(), staple.size());
    if (wolfSSL_set_tlsext_status_ocsp_resp(
            ssl, copy, static_cast<int>(staple.size())) != WOLFSSL_SUCCESS)
    {
        XFREE(copy, nullptr, DYNAMIC_TYPE_TMP_BUFFER);
        return WOLFSSL_OCSP_STATUS_CB_ALERT_FATAL;
    }
    return WOLFSSL_OCSP_STATUS_CB_OK;
}
#endif

#if defined(BOOST_COROSIO_WOLFSSL_CRL)
// CRL error callback for the soft-fail revocation policy.
//
// WolfSSL invokes this when no usable CRL entry was found for a
// certificate. Returning non-zero overrides that error to success. Only
// a missing CRL is waived: for an expired CRL WolfSSL reports
// CRL_CERT_DATE_ERR without looking the serial up, so waiving it would
// accept a certificate the expired CRL lists as revoked.
static int
wolfssl_crl_soft_fail_cb(
    int ret, WOLFSSL_CRL* /*crl*/, WOLFSSL_CERT_MANAGER* /*cm*/, void* /*ctx*/)
{
    return ret == CRL_MISSING ? 1 : 0;
}
#endif

#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
static int
verify_cd_ex_index() noexcept
{
    static int const idx = [] {
        int i = -1;
#if defined(HAVE_EX_DATA_CRYPTO)
        // Allocate a dedicated ex_data slot when the API is available.
        i = wolfSSL_CTX_get_ex_new_index(
            0, nullptr, nullptr, nullptr, nullptr);
#endif
        // wolfSSL_CTX_get_ex_new_index requires HAVE_EX_DATA_CRYPTO,
        // which OPENSSL_EXTRA does not imply. Where it is unavailable
        // (or returned slot 0, the OpenSSL-compat app-data slot),
        // fall back to a fixed non-app-data slot. corosio stores no
        // other ex_data on this WOLFSSL_CTX.
        if (i <= 0)
            i = 1;
        return i;
    }();
    return idx;
}

// Trampoline installed via wolfSSL_CTX_set_verify.
//
// This is only wired up when the linked WolfSSL was built with
// WOLFSSL_ALWAYS_VERIFY_CB (implied by --enable-opensslextra), which makes
// WolfSSL invoke the callback for every certificate including on success.
// Without it, WolfSSL calls the callback only on failure, so a callback
// that tightens verification would silently fail open; on such builds the
// callback is refused entirely (see engine::init).
//
// The context data is passed through WolfSSL's native cert callback context
// (wolfSSL_SetCertCbCtx / wolfSSL_CTX_SetCertCbCtx -> store->userCtx), with
// an ex_data fallback (compiled unconditionally because builds like vcpkg
// pass -DHAVE_EX_DATA via CMAKE_C_FLAGS without defining it in options.h).
// If the context pointer is ever missing when this trampoline runs, fail
// closed rather than fall back to preverified.
static int
wolfssl_verify_callback(int preverified, WOLFSSL_X509_STORE_CTX* store)
{
    tls_context_data const* cd = store
        ? static_cast<tls_context_data const*>(store->userCtx)
        : nullptr;
    if (!cd && store)
    {
        auto* ssl = static_cast<WOLFSSL*>(wolfSSL_X509_STORE_CTX_get_ex_data(
            store, wolfSSL_get_ex_data_X509_STORE_CTX_idx()));
        if (ssl)
        {
            WOLFSSL_CTX* wctx = wolfSSL_get_SSL_CTX(ssl);
            if (wctx)
                cd = static_cast<tls_context_data const*>(
                    wolfSSL_CTX_get_ex_data(wctx, verify_cd_ex_index()));
        }
    }
    if (!cd || !cd->verify_callback)
        return 0;

    // Expose the current certificate's DER so the callback can inspect it.
    // On OPENSSL_EXTRA builds (the only builds this trampoline runs on) the
    // current certificate is available via the compat API; get_der returns a
    // pointer into the certificate's own storage (no allocation, valid for
    // the callback's duration).
    unsigned char const* der = nullptr;
    std::size_t der_len      = 0;
    if (WOLFSSL_X509* cert = wolfSSL_X509_STORE_CTX_get_current_cert(store))
    {
        int sz                 = 0;
        unsigned char const* d = wolfSSL_X509_get_der(cert, &sz);
        if (d && sz > 0)
        {
            der     = d;
            der_len = static_cast<std::size_t>(sz);
        }
    }

    verify_context vc(
        store, der, der_len, wolfSSL_X509_STORE_CTX_get_error_depth(store));
    return cd->verify_callback(preverified != 0, vc) ? 1 : 0;
}

// The trampoline of a client that requires a staple: the callback may
// reject a certificate, but not accept one that WolfSSL rejected. WolfSSL
// adds a CA that the callback accepts to the ones that may sign the
// staple, and before 5.8.4, over TLS 1.3, it skips the staple check of a
// server certificate that only the callback accepted.
static int
wolfssl_reject_only_callback(int preverified, WOLFSSL_X509_STORE_CTX* store)
{
    int const accepted = wolfssl_verify_callback(preverified, store);
    return preverified ? accepted : 0;
}
#endif // WOLFSSL_ALWAYS_VERIFY_CB

// Select the WolfSSL method for a [min,max] version window. WolfSSL has
// no native set_max_proto_version (that API needs OPENSSL_EXTRA), so the
// ceiling is expressed by choosing a version-specific method; the floor
// is additionally enforced via wolfSSL_CTX_SetMinVersion.
inline WOLFSSL_METHOD*
wolfssl_method_for(bool server, tls_version min_v, tls_version max_v)
{
    if (min_v == tls_version::tls_1_3)
        return server ? wolfTLSv1_3_server_method()
                      : wolfTLSv1_3_client_method();
    if (max_v == tls_version::tls_1_2)
        return server ? wolfTLSv1_2_server_method()
                      : wolfTLSv1_2_client_method();
    return server ? wolfTLS_server_method() : wolfTLS_client_method();
}

inline int
wolfssl_min_version_const(tls_version v) noexcept
{
    return v == tls_version::tls_1_3 ? WOLFSSL_TLSV1_3 : WOLFSSL_TLSV1_2;
}

/** Cached WolfSSL contexts owning WOLFSSL_CTX for client and server.

    Created on first stream construction for a given tls_context,
    then reused for subsequent streams sharing that context.
    Maintains separate contexts for client and server roles since
    WolfSSL requires different method functions for each.
*/
class wolfssl_native_context : public native_context_base
{
public:
    WOLFSSL_CTX* client_ctx_;
    WOLFSSL_CTX* server_ctx_;
    // Reason the requested configuration could not be applied, latched
    // from the first failure so engine::init fails closed rather than
    // negotiate an unexpected version, ignore the requested ciphers,
    // weaken revocation (fail-open under soft_fail), or hand out a
    // handshake with an empty trust store. Zero means success; a negative
    // value is the library's own error code (e.g. a trust anchor that
    // would not load, which init surfaces so it is not misread as a
    // downstream ASN_NO_SIGNER_E); a positive value marks a config
    // failure with no library code (inverted window, rejected cipher).
    int setup_error_ = 0;
    // ALPN protocol list in WolfSSL's comma-separated format, built once
    // from the immutable protocol list. Installed per-session (client offer
    // / server candidates); caching it avoids rebuilding per connection.
    std::string alpn_list_;

    // Whether a client requires an OCSP staple, fixed with the
    // must-staple setting so the two cannot disagree.
    bool require_ocsp_staple_ = false;

    // How many CA certificates are sent after the entity certificate, or
    // more: for PEM, any other block in the chain counts too.
    std::size_t chain_cas_ = 0;

    // WolfSSL adds every CA certificate a peer sends, once it verifies,
    // to the context's certificate manager, where later sessions would
    // trust it without its validity dates and skip revocation checks
    // for it. Handshake steps hold this shared; dropping the learned
    // CAs holds it exclusively, so no step loses the intermediates it
    // added before verifying the leaf.
    std::shared_mutex chain_ca_mutex_;

    void forget_peer_cas() noexcept
    {
        std::unique_lock lock(chain_ca_mutex_);
        for (WOLFSSL_CTX* ctx : {client_ctx_, server_ctx_})
            if (ctx)
                std::ignore = wolfSSL_CertManagerUnloadIntermediateCerts(
                    wolfSSL_CTX_GetCertManager(ctx));
    }

    void apply_common_settings(WOLFSSL_CTX* ctx, tls_context_data const& cd)
    {
        if (!ctx)
            return;

        int verify_mode_flag = WOLFSSL_VERIFY_NONE;
        if (cd.verification_mode == tls_verify_mode::peer)
            verify_mode_flag = WOLFSSL_VERIFY_PEER;
        else if (cd.verification_mode == tls_verify_mode::require_peer)
            verify_mode_flag =
                WOLFSSL_VERIFY_PEER | WOLFSSL_VERIFY_FAIL_IF_NO_PEER_CERT;

        // On capable builds install the verify trampoline and attach the
        // context data via WolfSSL's native cert callback context, where
        // the trampoline recovers it from store->userCtx. On builds that
        // cannot honor the callback the handshake is refused in
        // engine::init instead.
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
        if (cd.verify_callback)
        {
            wolfSSL_CTX_SetCertCbCtx(
                ctx, const_cast<tls_context_data*>(&cd));
            wolfSSL_CTX_set_ex_data(
                ctx, verify_cd_ex_index(),
                const_cast<tls_context_data*>(&cd));
            wolfSSL_CTX_set_verify(
                ctx, verify_mode_flag,
                ctx == client_ctx_ && cd.require_ocsp_staple
                    ? wolfssl_reject_only_callback
                    : wolfssl_verify_callback);
        }
        else
            wolfSSL_CTX_set_verify(ctx, verify_mode_flag, nullptr);
#else
        wolfSSL_CTX_set_verify(ctx, verify_mode_flag, nullptr);
#endif

        // PKCS#12 bundle: decode cert + key with the native wolfcrypt API
        // (the wolfSSL_d2i_PKCS12_bio wrapper needs OPENSSL_EXTRA). CA/chain
        // entries inside the bundle are loaded and sent during the handshake
        // (see below).
        if (!cd.pkcs12_data.empty())
        {
            // A bundle that fails to decode or parse (wrong passphrase,
            // malformed) must not leave the context silently credential-less:
            // a client using PKCS#12 for mTLS would then fail open against a
            // verify_mode::peer server. Fail closed like every other setup
            // error.
            WC_PKCS12* p12 = wc_PKCS12_new();
            if (!p12)
                setup_error_ = setup_error_ ? setup_error_ : 1;
            else
            {
                byte* pkey         = nullptr;
                word32 pkeySz      = 0;
                byte* cert         = nullptr;
                word32 certSz      = 0;
                WC_DerCertList* ca = nullptr;
                if (wc_d2i_PKCS12(
                        reinterpret_cast<byte const*>(cd.pkcs12_data.data()),
                        static_cast<word32>(cd.pkcs12_data.size()), p12) != 0 ||
                    wc_PKCS12_parse(
                        p12, cd.pkcs12_password.c_str(), &pkey, &pkeySz, &cert,
                        &certSz, &ca) != 0)
                {
                    setup_error_ = setup_error_ ? setup_error_ : 1;
                }
                else
                {
                    if (cert && ca)
                    {
                        // Concatenate leaf + chain into one DER blob and load
                        // it as a chain so the intermediate(s) are sent during
                        // the handshake.
                        std::vector<unsigned char> chain(cert, cert + certSz);
                        chain_cas_ = 0;
                        for (WC_DerCertList* n = ca; n; n = n->next)
                        {
                            chain.insert(
                                chain.end(), n->buffer,
                                n->buffer + n->bufferSz);
                            ++chain_cas_;
                        }
                        if (wolfSSL_CTX_use_certificate_chain_buffer_format(
                                ctx, chain.data(),
                                static_cast<long>(chain.size()),
                                WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                            setup_error_ = setup_error_ ? setup_error_ : 1;
                    }
                    else if (cert)
                    {
                        if (wolfSSL_CTX_use_certificate_buffer(
                                ctx, cert, static_cast<long>(certSz),
                                WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                            setup_error_ = setup_error_ ? setup_error_ : 1;
                    }
                    if (pkey &&
                        wolfSSL_CTX_use_PrivateKey_buffer(
                            ctx, pkey, static_cast<long>(pkeySz),
                            WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                        setup_error_ = setup_error_ ? setup_error_ : 1;
#if !defined(NO_CHECK_PRIVATE_KEY)
                    if (cert && pkey &&
                        wolfSSL_CTX_check_private_key(ctx) != WOLFSSL_SUCCESS)
                        setup_error_ = setup_error_ ? setup_error_ : 1;
#endif
                    if (ca)
                        wc_FreeCertList(ca, nullptr);
                    if (pkey)
                        secure_erase(pkey, pkeySz);
                    XFREE(pkey, nullptr, DYNAMIC_TYPE_PKCS);
                    XFREE(cert, nullptr, DYNAMIC_TYPE_PKCS);
                }
                wc_PKCS12_free(p12);
            }
        }

        // Apply certificate chain if provided (entity cert + intermediates).
        // These discrete PEM/DER fields are an alternative credential source
        // to a PKCS#12 bundle; when a bundle was supplied it already loaded
        // the credential above, so skip them.
        // An entity credential that fails to load must not pass silently:
        // the handshake would run without the identity the caller
        // configured and fail remotely instead of at setup.
        if (cd.pkcs12_data.empty() && !cd.certificate_chain.empty())
        {
            if (wolfSSL_CTX_use_certificate_chain_buffer(
                    ctx,
                    reinterpret_cast<unsigned char const*>(
                        cd.certificate_chain.data()),
                    static_cast<long>(cd.certificate_chain.size())) !=
                WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : 1;
            constexpr std::string_view begin = "-----BEGIN ";
            std::size_t blocks               = 0;
            for (auto at = cd.certificate_chain.find(begin);
                 at != std::string::npos;
                 at = cd.certificate_chain.find(begin, at + begin.size()))
                ++blocks;
            chain_cas_ = blocks ? blocks - 1 : 0;
        }
        else if (cd.pkcs12_data.empty() && !cd.entity_certificate.empty())
        {
            // Only use single certificate if no chain provided
            int format = (cd.entity_cert_format == tls_file_format::pem)
                ? WOLFSSL_FILETYPE_PEM
                : WOLFSSL_FILETYPE_ASN1;
            if (wolfSSL_CTX_use_certificate_buffer(
                    ctx,
                    reinterpret_cast<unsigned char const*>(
                        cd.entity_certificate.data()),
                    static_cast<long>(cd.entity_certificate.size()),
                    format) != WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : 1;
        }

        // Apply private key if provided (skipped when a PKCS#12 bundle
        // already supplied the credential, as above).
        if (cd.pkcs12_data.empty() && !cd.private_key.empty())
        {
            if (cd.password_callback)
            {
                // Native wolfSSL APIs work without OPENSSL_EXTRA
                std::string password = cd.password_callback(
                    256, tls_password_purpose::for_reading);

                if (cd.private_key_format == tls_file_format::pem)
                {
                    std::vector<unsigned char> der_buf(cd.private_key.size());
                    int der_len = wc_KeyPemToDer(
                        reinterpret_cast<unsigned char const*>(
                            cd.private_key.data()),
                        static_cast<int>(cd.private_key.size()), der_buf.data(),
                        static_cast<int>(der_buf.size()), password.c_str());

                    if (der_len <= 0 ||
                        wolfSSL_CTX_use_PrivateKey_buffer(
                            ctx, der_buf.data(), der_len,
                            WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                        setup_error_ = setup_error_ ? setup_error_ : 1;
                    secure_erase(der_buf.data(), der_buf.size());
                }
                else
                {
                    // Encrypted PKCS#8 DER - decrypt in place on a copy
                    std::vector<unsigned char> der_buf(
                        cd.private_key.begin(), cd.private_key.end());
                    int dec_len = wc_DecryptPKCS8Key(
                        der_buf.data(), static_cast<word32>(der_buf.size()),
                        password.c_str(), static_cast<int>(password.size()));

                    if (dec_len > 0)
                    {
                        if (wolfSSL_CTX_use_PrivateKey_buffer(
                                ctx, der_buf.data(), dec_len,
                                WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                            setup_error_ = setup_error_ ? setup_error_ : 1;
                    }
                    else
                    {
                        // Not encrypted or decryption failed - try loading directly
                        if (wolfSSL_CTX_use_PrivateKey_buffer(
                                ctx,
                                reinterpret_cast<unsigned char const*>(
                                    cd.private_key.data()),
                                static_cast<long>(cd.private_key.size()),
                                WOLFSSL_FILETYPE_ASN1) != WOLFSSL_SUCCESS)
                            setup_error_ = setup_error_ ? setup_error_ : 1;
                    }
                    secure_erase(der_buf.data(), der_buf.size());
                }
                secure_erase(password);
            }
            else
            {
                int format = (cd.private_key_format == tls_file_format::pem)
                    ? WOLFSSL_FILETYPE_PEM
                    : WOLFSSL_FILETYPE_ASN1;
                if (wolfSSL_CTX_use_PrivateKey_buffer(
                        ctx,
                        reinterpret_cast<unsigned char const*>(
                            cd.private_key.data()),
                        static_cast<long>(cd.private_key.size()),
                        format) != WOLFSSL_SUCCESS)
                    setup_error_ = setup_error_ ? setup_error_ : 1;
            }
        }

#if !defined(NO_CHECK_PRIVATE_KEY)
        if (cd.pkcs12_data.empty() &&
            (!cd.certificate_chain.empty() || !cd.entity_certificate.empty()) &&
            !cd.private_key.empty())
        {
            if (wolfSSL_CTX_check_private_key(ctx) != WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : 1;
        }
#endif

        for (auto const& ca : cd.ca_certificates)
        {
            // A trust anchor that fails to load must not pass silently: the
            // context would then verify against an empty store and every
            // handshake would fail ASN_NO_SIGNER_E. Fail closed and keep the
            // library's reason so init reports it directly. A bundle fails
            // only when none of its certificates load: WolfSSL rejects
            // roots that system bundles ship (expired ones under peer
            // verification, serial number 0 on some builds), and failing
            // on those would reject the whole store. An empty buffer
            // returns 0 rather than an error code.
            int const ret = wolfSSL_CTX_load_verify_buffer(
                ctx, reinterpret_cast<unsigned char const*>(ca.data()),
                static_cast<long>(ca.size()), WOLFSSL_FILETYPE_PEM);
            if (ret != WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : (ret ? ret : 1);
        }

        // Trust anchors from the system store and explicit directories.
        // A failing source is left unloaded rather than aborting context
        // creation.
#ifdef WOLFSSL_SYS_CA_CERTS
        if (cd.use_default_verify_paths)
            wolfSSL_CTX_load_system_CA_certs(ctx);
#endif
        for (auto const& path : cd.verify_paths)
            wolfSSL_CTX_load_verify_locations(ctx, nullptr, path.c_str());

        // Enforce the version floor. The method chosen in the ctor sets the
        // ceiling; SetMinVersion pins the floor (the range method would
        // otherwise permit older versions the build still supports). An
        // inverted window (min > max) is silently reduced to a min-only
        // context by wolfssl_method_for, so catch it explicitly and fail
        // closed rather than negotiate an unexpected version.
        if (cd.min_version > cd.max_version)
            setup_error_ = setup_error_ ? setup_error_ : 1;
        if (wolfSSL_CTX_SetMinVersion(
                ctx, wolfssl_min_version_const(cd.min_version)) !=
            WOLFSSL_SUCCESS)
            setup_error_ = setup_error_ ? setup_error_ : 1;

        // Apply verify depth
        wolfSSL_CTX_set_verify_depth(ctx, cd.verify_depth);

        // Cipher configuration. WolfSSL accepts TLS 1.2 and TLS 1.3 suite
        // names in a single colon-separated list, so merge both fields.
        if (!cd.ciphersuites.empty() || !cd.ciphersuites_tls13.empty())
        {
            std::string list = cd.ciphersuites;
            if (!cd.ciphersuites_tls13.empty())
            {
                if (!list.empty())
                    list.push_back(':');
                list.append(cd.ciphersuites_tls13);
            }
            // A cipher list the library rejects must not silently fall back
            // to the default suites; fail closed instead.
            if (wolfSSL_CTX_set_cipher_list(ctx, list.c_str()) !=
                WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : 1;
        }

#if defined(BOOST_COROSIO_WOLFSSL_CRL)
        // Certificate revocation via CRLs (fuller builds only; on any
        // other build, engine::init fails closed instead).
        if (cd.revocation != tls_revocation_policy::disabled)
        {
            // Every certificate in the chain: a revoked intermediate CA
            // must not keep issuing trusted certificates.
            if (wolfSSL_CTX_EnableCRL(
                    ctx, WOLFSSL_CRL_CHECK | WOLFSSL_CRL_CHECKALL) !=
                WOLFSSL_SUCCESS)
                setup_error_ = setup_error_ ? setup_error_ : 1;
            for (auto const& crl : cd.crls)
                if (!load_crl(ctx, crl))
                    setup_error_ = setup_error_ ? setup_error_ : 1;
            // soft_fail tolerates an undeterminable revocation status (no CRL
            // loaded for a cert). Without this, WolfSSL's WOLFSSL_CRL_CHECK
            // hard-fails with CRL_MISSING; the callback downgrades that to
            // success while still rejecting a cert that a loaded CRL actually
            // revokes.
            if (cd.revocation == tls_revocation_policy::soft_fail)
                wolfSSL_CTX_SetCRL_ErrorCb(
                    ctx, &detail::wolfssl_crl_soft_fail_cb, nullptr);
        }
#endif
    }

#if defined(BOOST_COROSIO_WOLFSSL_CRL)
    /** Load one CRL entry, PEM or DER, into @p ctx.

        A PEM entry may hold several CRLs. WolfSSL parses only the first
        of a buffer, so each block goes in on its own; one dropped would
        leave its certificates' status unknown, which soft_fail accepts.
        A block repeated within the entry is loaded once. WolfSSL keeps
        one CRL per issuer: a higher CRL number replaces the held one,
        anything else is rejected. The rejection fails the entry, since
        skipping the CRL could drop revocations the held one lacks.

        @return `false` if any CRL of the entry fails to load.
    */
    static bool load_crl(WOLFSSL_CTX* ctx, std::string_view crl) noexcept
    {
        auto load = [ctx](std::string_view s, int type) {
            return wolfSSL_CTX_LoadCRLBuffer(
                       ctx, reinterpret_cast<unsigned char const*>(s.data()),
                       static_cast<long>(s.size()), type) == WOLFSSL_SUCCESS;
        };

        constexpr std::string_view begin = "-----BEGIN X509 CRL-----";
        constexpr std::string_view end   = "-----END X509 CRL-----";
        std::size_t pos                  = crl.find(begin);
        if (pos == std::string_view::npos)
            return load(crl, WOLFSSL_FILETYPE_PEM) ||
                load(crl, WOLFSSL_FILETYPE_ASN1);
        do
        {
            auto const stop = crl.find(end, pos);
            if (stop == std::string_view::npos)
                return false;
            auto const next  = stop + end.size();
            auto const block = crl.substr(pos, next - pos);
            if (crl.substr(0, pos).find(block) == std::string_view::npos &&
                !load(block, WOLFSSL_FILETYPE_PEM))
                return false;
            pos = crl.find(begin, next);
        }
        while (pos != std::string_view::npos);
        return true;
    }
#endif

    explicit wolfssl_native_context(tls_context_data const& cd)
        : client_ctx_(nullptr)
        , server_ctx_(nullptr)
    {
        // Create separate contexts for client and server, choosing the
        // method that honors the configured protocol version window.
        client_ctx_ = wolfSSL_CTX_new(
            wolfssl_method_for(false, cd.min_version, cd.max_version));
        server_ctx_ = wolfSSL_CTX_new(
            wolfssl_method_for(true, cd.min_version, cd.max_version));

        // The construction below can throw (std::string/vector
        // allocation); a constructor exception skips this object's own
        // destructor, so the two raw WOLFSSL_CTX* would otherwise leak.
        try
        {
            apply_common_settings(client_ctx_, cd);
            apply_common_settings(server_ctx_, cd);

            // WolfSSL's server session cache is process-global and matches
            // by session ID without isolating sessions per WOLFSSL_CTX.
            // Disable it so a session established on one tls_context
            // cannot resume on another (which would bypass require_peer
            // and cipher restrictions).
            if (server_ctx_)
                wolfSSL_CTX_set_session_cache_mode(
                    server_ctx_, WOLFSSL_SESS_CACHE_OFF);

            // OCSP stapling. A client asks for a staple per session, in
            // engine::init; must-staple fails a handshake without a
            // usable one. OCSP lookups stay off: with them on, WolfSSL
            // would accept a missing staple after an online check, or
            // assume good for a certificate that names no responder. A
            // role that is not supported is left alone, for engine::init
            // to refuse.
            require_ocsp_staple_ = cd.require_ocsp_staple;
#if defined(BOOST_COROSIO_WOLFSSL_OCSP_CLIENT)
            if (client_ctx_ && require_ocsp_staple_ &&
                wolfssl_supports_ocsp(tls_role::client) &&
                (wolfSSL_CTX_EnableOCSPStapling(client_ctx_) !=
                     WOLFSSL_SUCCESS ||
                 wolfSSL_CTX_EnableOCSPMustStaple(client_ctx_) !=
                     WOLFSSL_SUCCESS))
                setup_error_ = setup_error_ ? setup_error_ : 1;
#endif
#if defined(BOOST_COROSIO_WOLFSSL_OCSP_SERVER)
            if (server_ctx_ && !cd.ocsp_staple.empty() &&
                wolfssl_supports_ocsp(tls_role::server) &&
                (wolfSSL_CTX_set_tlsext_status_cb(
                     server_ctx_, wolfssl_ocsp_status_callback) !=
                     WOLFSSL_SUCCESS ||
                 wolfSSL_CTX_set_tlsext_status_arg(
                     server_ctx_, const_cast<tls_context_data*>(&cd)) !=
                     WOLFSSL_SUCCESS))
                setup_error_ = setup_error_ ? setup_error_ : 1;
#endif

            // Encode the ALPN protocol list once (comma-separated); each
            // session installs it via wolfSSL_UseALPN in engine::init.
            for (auto const& p : cd.alpn_protocols)
            {
                if (!alpn_list_.empty())
                    alpn_list_.push_back(',');
                alpn_list_.append(p);
            }

            // Set SNI callback on server context if provided
            if (server_ctx_ && cd.servername_callback)
            {
                wolfSSL_CTX_set_servername_callback(
                    server_ctx_, wolfssl_sni_callback);
                wolfSSL_CTX_set_servername_arg(
                    server_ctx_, const_cast<tls_context_data*>(&cd));
            }
        }
        catch (...)
        {
            if (client_ctx_)
                wolfSSL_CTX_free(client_ctx_);
            if (server_ctx_)
                wolfSSL_CTX_free(server_ctx_);
            throw;
        }
    }

    ~wolfssl_native_context() override
    {
        if (client_ctx_)
            wolfSSL_CTX_free(client_ctx_);
        if (server_ctx_)
            wolfSSL_CTX_free(server_ctx_);
    }
};

/** Get or create cached wolfssl_native_context for this context.

    @param cd The context implementation.

    @return Pointer to the cached native context wrapper.
*/
inline wolfssl_native_context*
get_wolfssl_native_context(tls_context_data const& cd)
{
    static char key;
    auto* p = cd.find(&key, [&] { return new wolfssl_native_context(cd); });
    return static_cast<wolfssl_native_context*>(p);
}

//
// engine
//

namespace wolfssl {

engine::~engine()
{
    if (ssl_)
        wolfSSL_free(ssl_);
    // WOLFSSL_CTX* is owned by the cached native context, not freed here
}

engine::engine()
{
    in_.resize(staging_size);
    out_.resize(staging_size);
}

std::size_t
engine::readable_input()
{
    std::size_t const staged = in_len_ - in_pos_;
    if (!hold_certificates_)
        return staged;
    if (released_ > 0)
        return released_;

    // Anything unexpected ends the hold and leaves the bytes to WolfSSL.
    // That is safe: at worst WolfSSL checks the staple in a later step,
    // when the learned CAs are gone, and rejects it.
    auto const let_go = [&] {
        hold_certificates_ = false;
        return staged;
    };

    constexpr std::size_t record_header = 5;
    constexpr unsigned char alert       = 21;
    constexpr unsigned char handshake   = 22;
    constexpr unsigned char certificate = 11;
    constexpr unsigned char hello_done  = 14;
    auto const* const p =
        reinterpret_cast<unsigned char const*>(in_.data()) + in_pos_;

    // Resume after the records already held, so each is parsed once.
    for (std::size_t off = messages_.held; staged - off >= record_header;)
    {
        // A resumed session, or an encrypted TLS 1.3 record.
        if (p[off] != handshake && p[off] != alert)
            return let_go();
        std::size_t const len = std::size_t{p[off + 3]} << 8 | p[off + 4];
        if (len > max_record_plaintext)
            return let_go();
        std::size_t const end = off + record_header + len;
        if (end > staged)
            break;

        // The handshake goes on after a warning, such as
        // unrecognized_name, but not after a fatal alert or a
        // close_notify.
        if (p[off] == alert &&
            (len != 2 || p[off + record_header] != 1 ||
             p[off + record_header + 1] == 0))
            return let_go();

        // Messages may share a record or span several.
        for (std::size_t i = off + record_header;
             p[off] == handshake && i < end;)
        {
            if (messages_.header_len < 4)
            {
                if (messages_.header_len == 0)
                {
                    messages_.type      = p[i];
                    messages_.body_left = 0;
                    messages_.certificates =
                        messages_.certificates || messages_.type == certificate;
                }
                else
                    messages_.body_left = messages_.body_left << 8 | p[i];
                ++messages_.header_len;
                ++i;
            }
            else
            {
                std::size_t const n = (std::min)(messages_.body_left, end - i);
                messages_.body_left -= n;
                i += n;
            }
            if (messages_.header_len == 4 && messages_.body_left == 0)
            {
                if (messages_.type == hello_done)
                    return let_go();
                messages_.header_len = 0;
            }
        }
        off = end;

        // Never hold what comes before the certificates: after a TLS 1.3
        // HelloRetryRequest, the server waits for the client.
        if (!messages_.certificates)
        {
            released_ = off;
            return released_;
        }
        messages_.held = off;
    }
    return staged < max_held_input ? 0 : let_go();
}

int
engine::recv_callback(WOLFSSL*, char* buf, int sz, void* ctx)
{
    auto* self = static_cast<engine*>(ctx);

    std::size_t const available = self->readable_input();
    if (available == 0)
        return WOLFSSL_CBIO_ERR_WANT_READ;

    std::size_t to_copy = (std::min)(available, static_cast<std::size_t>(sz));
    std::memcpy(buf, self->in_.data() + self->in_pos_, to_copy);
    self->in_pos_ += to_copy;
    if (self->hold_certificates_)
        self->released_ -= to_copy;

    if (self->in_pos_ == self->in_len_)
    {
        self->in_pos_ = 0;
        self->in_len_ = 0;
    }
    return static_cast<int>(to_copy);
}

int
engine::send_callback(WOLFSSL*, char* buf, int sz, void* ctx)
{
    auto* self   = static_cast<engine*>(ctx);
    auto const n = static_cast<std::size_t>(sz);

    if (self->take_all_output_)
    {
        // Never return WANT_WRITE during a single-record wolfSSL_write:
        // wolfSSL relies on its internal outputBuffer staying non-empty
        // to resume an interrupted SendData, and a concurrent
        // wolfSSL_read (e.g. a TLS 1.3 KeyUpdate response) flushes that
        // buffer, causing a retry to re-encrypt already-sent plaintext.
        //
        // Nor during a handshake step: wolfSSL 5.8.4 resumes a TLS 1.3
        // Certificate message of several records at the wrong place, and
        // sends a corrupt one. A long chain or a large staple makes such
        // a message. Our own credentials bound the size of a step's
        // output.
        if (self->out_len_ + n > self->out_.size())
        {
            try
            {
                self->out_.resize(self->out_len_ + n);
            }
            catch (...)
            {
                return WOLFSSL_CBIO_ERR_GENERAL;
            }
        }
        std::memcpy(self->out_.data() + self->out_len_, buf, n);
        self->out_len_ += n;
        return sz;
    }

    if (self->out_len_ >= staging_size)
        return WOLFSSL_CBIO_ERR_WANT_WRITE;

    std::size_t available = staging_size - self->out_len_;
    std::size_t to_copy   = (std::min)(available, n);
    std::memcpy(self->out_.data() + self->out_len_, buf, to_copy);
    self->out_len_ += to_copy;

    return static_cast<int>(to_copy);
}

std::error_code
engine::init(tls_context const& ctx, tls_role role, std::string const& hostname)
{
    if (ssl_)
        return {};
    if (is_empty_tls_context(ctx))
        return std::make_error_code(std::errc::invalid_argument);

    auto& cd     = get_tls_context_data(ctx);
    auto* native = get_wolfssl_native_context(cd);
    if (!native)
    {
        return std::error_code(
            wolfSSL_get_error(nullptr, 0), wolfssl_category());
    }

    // A requested configuration could not be applied when the native
    // context was built (inverted protocol window, rejected cipher/
    // version, an unparseable CRL, or a trust anchor that would not load).
    // Fail closed rather than proceed with weakened or unexpected settings;
    // a negative code is the library's own reason (surfaced so a failed
    // trust load is not misread as a downstream verify miss), a positive
    // marker is a config failure with no library code.
    if (native->setup_error_ != 0)
        return native->setup_error_ < 0
            ? std::error_code(native->setup_error_, wolfssl_category())
            : std::make_error_code(std::errc::invalid_argument);

    native_ = native;
    WOLFSSL_CTX* native_ctx =
        (role == tls_role::client) ? native->client_ctx_ : native->server_ctx_;

    if (!native_ctx)
    {
        return std::error_code(
            wolfSSL_get_error(nullptr, 0), wolfssl_category());
    }

    ssl_ = wolfSSL_new(native_ctx);
    if (!ssl_)
    {
        int err = wolfSSL_get_error(nullptr, 0);
        return std::error_code(err, wolfssl_category());
    }

    // Route all session I/O through the engine's staging buffers
    wolfSSL_SSLSetIORecv(ssl_, &engine::recv_callback);
    wolfSSL_SSLSetIOSend(ssl_, &engine::send_callback);
    wolfSSL_SetIOReadCtx(ssl_, this);
    wolfSSL_SetIOWriteCtx(ssl_, this);

    // Verify callback handling.
    if (cd.verify_callback)
    {
#if defined(WOLFSSL_ALWAYS_VERIFY_CB)
        // Set per-session cert callback context so store->userCtx is
        // populated on all wolfSSL versions even without HAVE_EX_DATA.
        wolfSSL_SetCertCbCtx(ssl_, const_cast<tls_context_data*>(&cd));
#else
        // This WolfSSL build invokes the verify callback only on failure,
        // never on success, so a callback that tightens verification
        // (e.g. certificate pinning) would silently fail open. Rather
        // than mislead, refuse the connection. Rebuild WolfSSL with
        // WOLFSSL_ALWAYS_VERIFY_CB (e.g. --enable-opensslextra) to use
        // verify callbacks, or omit the callback.
        //
        // Free the session first: leaving ssl_ non-null would let a
        // retried handshake() pass the `if (ssl_) return {}` sentinel and
        // proceed on this unconfigured (and unsupported) session.
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::function_not_supported);
#endif
    }

    // ALPN. Both client (offer) and server (candidate list) install
    // the same protocol list; WolfSSL negotiates from it.
    if (!cd.alpn_protocols.empty())
    {
#if defined(HAVE_ALPN)
        // FAILED_ON_MISMATCH: on no shared protocol the server aborts the
        // handshake with a fatal no_application_protocol alert (RFC 7301
        // §3.2). A non-success return means the offer was not installed;
        // fail closed rather than proceed.
        if (wolfSSL_UseALPN(
                ssl_, native->alpn_list_.data(),
                static_cast<unsigned int>(native->alpn_list_.size()),
                WOLFSSL_ALPN_FAILED_ON_MISMATCH) != WOLFSSL_SUCCESS)
        {
            // Leaving ssl_ non-null would let a retried handshake()
            // pass the `if (ssl_) return {}` sentinel and proceed on
            // this half-configured session (every sibling failure
            // branch in this function frees and nulls it).
            wolfSSL_free(ssl_);
            ssl_ = nullptr;
            return std::make_error_code(std::errc::invalid_argument);
        }
#else
        // This WolfSSL build cannot negotiate ALPN. An application that
        // offered protocols (and may read alpn_protocol() expecting a
        // result) must not silently proceed with none; fail closed.
        // Rebuild WolfSSL with HAVE_ALPN to enable ALPN.
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::function_not_supported);
#endif
    }

#if !defined(BOOST_COROSIO_WOLFSSL_CRL)
    // Revocation via CRL requires WolfSSL 5.7.4 with HAVE_CRL. When a
    // policy actually requests checking, fail closed rather than skip it
    // silently. Gate on the policy alone: a CRL supplied while the policy
    // stays disabled is inert by contract (consulted only when the policy
    // is not disabled), so that config must work here as it does
    // everywhere else.
    if (cd.revocation != tls_revocation_policy::disabled)
    {
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::function_not_supported);
    }
#endif

    // OCSP stapling. A build that cannot staple or check a staple in
    // this role fails closed rather than skip what was configured. So
    // does a client whose other settings would lose a check. With a
    // revocation policy, WolfSSL skips the CRL check of a certificate
    // whose status it asked to be stapled.
    bool const require_staple =
        role == tls_role::client && native->require_ocsp_staple_;
    bool const wants_ocsp =
        role == tls_role::client ? require_staple : !cd.ocsp_staple.empty();
    bool unenforceable = cd.revocation != tls_revocation_policy::disabled;
#if defined(BOOST_COROSIO_WOLFSSL_APPLE_NATIVE_TRUST)
    // Apple's validation does not give WolfSSL the anchors, without which
    // it cannot verify the staple's signer. Before 5.9.0 it also skips
    // the check.
    unenforceable = unenforceable || cd.use_default_verify_paths;
#endif
    if ((wants_ocsp && !wolfssl_supports_ocsp(role)) ||
        (require_staple && unenforceable))
    {
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::function_not_supported);
    }
    if (role == tls_role::server && wants_ocsp &&
        native->chain_cas_ > max_stapled_cas)
    {
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::invalid_argument);
    }
#if defined(BOOST_COROSIO_WOLFSSL_OCSP_CLIENT)
    // No nonce: a stapled response is fetched before the handshake.
    if (require_staple &&
        wolfSSL_UseOCSPStapling(ssl_, WOLFSSL_CSR_OCSP, 0) != WOLFSSL_SUCCESS)
    {
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
        return std::make_error_code(std::errc::invalid_argument);
    }
#endif
    hold_certificates_ = require_staple;

    // Apply per-session config (SNI + hostname verification)
    if (role == tls_role::client && !hostname.empty())
    {
        // Reject embedded NUL bytes before handing hostname to NUL-terminated
        // WolfSSL C-string APIs so length-aware checks and verification agree.
        if (hostname.find('\0') != std::string::npos)
        {
            wolfSSL_free(ssl_);
            ssl_ = nullptr;
            return std::make_error_code(std::errc::invalid_argument);
        }

        if (is_ip_literal(hostname))
        {
            // RFC 6066 excludes IP literals from SNI; the literal
            // must match the certificate's iPAddress entries.
            // Enforcement needs both flags: OPENSSL_EXTRA routes
            // the address into the verify params that the cert
            // check consults, and WOLFSSL_IP_ALT_NAME makes the
            // parser record iPAddress entries at all.
#if defined(OPENSSL_EXTRA) && defined(WOLFSSL_IP_ALT_NAME)
            // Install via the verify params directly, not
            // wolfSSL_check_ip_address: that wrapper reports
            // success even when enforcement is compiled out, and
            // binding these OPENSSL_EXTRA-only symbols makes a
            // run against a downgraded WolfSSL fail at load
            // rather than skip the check silently.
            WOLFSSL_X509_VERIFY_PARAM* vp = wolfSSL_get0_param(ssl_);
            if (!vp ||
                wolfSSL_X509_VERIFY_PARAM_set1_ip_asc(vp, hostname.c_str()) !=
                    WOLFSSL_SUCCESS)
            {
                // Fail closed rather than handshake without the
                // requested name check.
                wolfSSL_free(ssl_);
                ssl_ = nullptr;
                return std::make_error_code(std::errc::invalid_argument);
            }
#else
            wolfSSL_free(ssl_);
            ssl_ = nullptr;
            return std::make_error_code(std::errc::function_not_supported);
#endif
        }
        else
        {
            if (hostname.size() > 255)
            {
                wolfSSL_free(ssl_);
                ssl_ = nullptr;
                return std::make_error_code(std::errc::invalid_argument);
            }
            // Set SNI extension so server knows which cert to present
            int ret = wolfSSL_UseSNI(
                ssl_, WOLFSSL_SNI_HOST_NAME, hostname.data(),
                static_cast<unsigned short>(hostname.size()));

            // Enable hostname verification (checks CN/SAN in peer cert)
            if (ret == WOLFSSL_SUCCESS)
                ret = wolfSSL_check_domain_name(ssl_, hostname.c_str());

            if (ret != WOLFSSL_SUCCESS)
            {
                // Fail closed rather than handshake without the
                // requested name check.
                wolfSSL_free(ssl_);
                ssl_ = nullptr;
                return std::make_error_code(std::errc::invalid_argument);
            }
        }
    }

    return {};
}

void
engine::reset()
{
    // The session is released rather than cleared: the next init
    // rebuilds it from the (possibly different) role's context, so a
    // rechanged hostname or role is honored. Staging allocations kept.
    if (ssl_)
    {
        wolfSSL_free(ssl_);
        ssl_ = nullptr;
    }
    in_pos_                = 0;
    in_len_                = 0;
    out_len_               = 0;
    received_close_notify_ = false;
    shutdown_dropped_data_ = false;
    hold_certificates_     = false;
    released_              = 0;
    messages_              = {};
}

void
engine::capture_alpn([[maybe_unused]] std::string& out) const
{
#if defined(HAVE_ALPN)
    char* name        = nullptr;
    unsigned short sz = 0;
    if (wolfSSL_ALPN_GetProtocol(ssl_, &name, &sz) == WOLFSSL_SUCCESS && name &&
        sz)
        out.assign(name, sz);
#endif
}

engine_result
engine::perform(engine_op op, void* data, std::size_t len)
{
    int ret = 0;
    switch (op)
    {
    case engine_op::handshake_client:
    case engine_op::handshake_server:
    {
        {
            std::shared_lock lock(native_->chain_ca_mutex_);
            take_all_output_ = true;
            ret              = op == engine_op::handshake_client
                             ? wolfSSL_connect(ssl_)
                             : wolfSSL_accept(ssl_);
            take_all_output_ = false;
        }
        int const herr =
            ret == WOLFSSL_SUCCESS ? 0 : wolfSSL_get_error(ssl_, ret);
        bool const in_progress = herr == WOLFSSL_ERROR_WANT_READ ||
            herr == WOLFSSL_ERROR_WANT_WRITE;
        // A handshake that requires a staple needs the CAs it learned only
        // within one step, so its context drops them after each: a server
        // that stalls must not keep them trusted. Steps that run at the
        // same time do share them, freshly verified.
        if (!in_progress || native_->require_ocsp_staple_)
            native_->forget_peer_cas();
        break;
    }
    case engine_op::read:
        if (shutdown_dropped_data_)
            return {
                engine_want::done,
                std::error_code(APP_DATA_READY, wolfssl_category()), 0};
        ret = wolfSSL_read(ssl_, data, static_cast<int>(len));
        break;
    case engine_op::write:
    {
        // Flush before starting a new record when staging is already
        // at or above staging_size so out_ remains bounded.
        if (out_len_ >= staging_size)
            return {engine_want::output_then_retry, {}, 0};

        // Clamp to one TLS record and ensure out_ can absorb the whole
        // encrypted record before entering wolfSSL's C frame, so
        // wolfSSL_write never parks mid-record on WANT_WRITE.
        std::size_t const chunk = (std::min)(len, max_record_plaintext);
        if (out_.size() < out_len_ + staging_size)
            out_.resize(out_len_ + staging_size);

        take_all_output_ = true;
        ret              = wolfSSL_write(ssl_, data, static_cast<int>(chunk));
        take_all_output_ = false;
        break;
    }
    case engine_op::shutdown:
    {
        // Both close_notifies already exchanged: the bidirectional close
        // is complete. Re-calling wolfSSL_shutdown on some builds
        // re-initiates the close (clearing RECEIVED_SHUTDOWN and re-queuing
        // a close_notify), then blocks forever awaiting a close_notify the
        // completed peer never resends. Requiring the SENT bit too is
        // essential: a peer that has only *received* a close_notify (e.g.
        // drained it from a prior read) must still send its own, so this
        // must not short-circuit before wolfSSL_shutdown queues it.
        if ((wolfSSL_get_shutdown(ssl_) &
             (WOLFSSL_SENT_SHUTDOWN | WOLFSSL_RECEIVED_SHUTDOWN)) ==
            (WOLFSSL_SENT_SHUTDOWN | WOLFSSL_RECEIVED_SHUTDOWN))
            // A close_notify staged by an earlier re-query still needs to
            // reach the peer, so keep the flush verdict rather than a bare
            // done when output remains.
            return {
                pending_output() > 0 ? engine_want::output_then_done
                                     : engine_want::done,
                {},
                0};

        bool const resumed =
            (wolfSSL_get_shutdown(ssl_) & WOLFSSL_SENT_SHUTDOWN) != 0;
        ret = wolfSSL_shutdown(ssl_);
        // wolfSSL_shutdown returns after each non-alert record (a session
        // ticket, application data), as SHUTDOWN_NOT_DONE or WANT_READ,
        // even when the peer's close_notify is already staged behind it.
        // Keep feeding it what is staged; parking on the transport would
        // wait for bytes that have already arrived.
        while (resumed &&
               (ret == WOLFSSL_SHUTDOWN_NOT_DONE ||
                (ret != WOLFSSL_SUCCESS &&
                 wolfSSL_get_error(ssl_, ret) == WOLFSSL_ERROR_WANT_READ)))
        {
            // wolfSSL will not look past application data nobody has
            // read. Like OpenSSL, drop it and fail the shutdown rather
            // than hand it to a later read.
            if (wolfSSL_pending(ssl_) > 0)
            {
                char sink[256];
                while (wolfSSL_pending(ssl_) > 0 &&
                       wolfSSL_read(ssl_, sink, sizeof(sink)) > 0)
                {
                }
                shutdown_dropped_data_ = true;
                return {
                    pending_output() > 0 ? engine_want::output_then_done
                                         : engine_want::done,
                    std::error_code(APP_DATA_READY, wolfssl_category()), 0};
            }

            auto const staged = in_len_ - in_pos_;
            if (staged == 0)
                break;
            ret = wolfSSL_shutdown(ssl_);
            if (in_len_ - in_pos_ == staged && wolfSSL_pending(ssl_) == 0)
                break;
        }
        break;
    }
    }

    // Some wolfSSL builds clear the shutdown bitmask on a read that
    // follows a completed close, so latch the peer's close_notify the
    // moment it is first observed; every later read must still report end
    // of stream even after the session has forgotten it.
    if (wolfSSL_get_shutdown(ssl_) & WOLFSSL_RECEIVED_SHUTDOWN)
        received_close_notify_ = true;

    if (op == engine_op::shutdown)
    {
        // Shutdown has its own dispatch: a completed bidirectional
        // close and the waiting-for-close_notify state use dedicated
        // return values rather than the error channel.
        if (ret == WOLFSSL_SUCCESS)
            return {
                pending_output() > 0 ? engine_want::output_then_done
                                     : engine_want::done,
                {},
                0};

        int const err = ret == WOLFSSL_SHUTDOWN_NOT_DONE
            ? 0
            : wolfSSL_get_error(ssl_, ret);

        if (err == WOLFSSL_ERROR_WANT_WRITE)
            return {engine_want::output_then_retry, {}, 0};

        // Once both sides have exchanged close_notify, never park for
        // more input: some wolfSSL builds report SHUTDOWN_NOT_DONE or
        // WANT_READ from a second shutdown on an already-closed
        // session, which would otherwise read the transport for bytes
        // that never come.
        if (received_shutdown() &&
            (wolfSSL_get_shutdown(ssl_) & WOLFSSL_SENT_SHUTDOWN) != 0 &&
            (ret == WOLFSSL_SHUTDOWN_NOT_DONE ||
             err == WOLFSSL_ERROR_WANT_READ))
            return {
                pending_output() > 0 ? engine_want::output_then_done
                                     : engine_want::done,
                {},
                0};

        // Our close_notify was queued but the peer's has not arrived
        // yet: flush it, then read for it.
        if (ret == WOLFSSL_SHUTDOWN_NOT_DONE)
            return {
                pending_output() > 0 ? engine_want::output_then_retry
                                     : engine_want::input,
                {},
                0};

        // A shutdown queried with nothing staged reports WANT_READ
        // while it awaits the peer's close_notify; the retry protocol
        // reaches this state (it re-runs the shutdown after a flush,
        // before new input arrives), so route it to the same
        // flush-then-fill treatment as SHUTDOWN_NOT_DONE.
        if (err == WOLFSSL_ERROR_WANT_READ)
            return {
                pending_output() > 0 ? engine_want::output_then_retry
                                     : engine_want::input,
                {},
                0};

        // A close_notify that races a concurrently parked read
        // surfaces here (ret == WOLFSSL_FATAL_ERROR) rather than
        // through SHUTDOWN_NOT_DONE, but it is still a completed
        // bidirectional shutdown, not an error.
        if (is_zero_return_error(err))
            return {
                pending_output() > 0 ? engine_want::output_then_done
                                     : engine_want::done,
                {},
                0};

        return {
            pending_output() > 0 ? engine_want::output_then_done
                                 : engine_want::done,
            std::error_code(err, wolfssl_category()), 0};
    }

    bool const transfer = op == engine_op::read || op == engine_op::write;

    if (transfer ? ret > 0 : ret == WOLFSSL_SUCCESS)
        return {
            pending_output() > 0 ? engine_want::output_then_done
                                 : engine_want::done,
            {},
            transfer ? static_cast<std::size_t>(ret) : 0};

    int const err = wolfSSL_get_error(ssl_, ret);

    if (err == WOLFSSL_ERROR_WANT_WRITE)
        return {engine_want::output_then_retry, {}, 0};

    if (err == WOLFSSL_ERROR_WANT_READ)
    {
        // A read issued after the peer's close_notify was already
        // received must report end of stream, not park on the transport
        // for bytes that will never arrive. wolfSSL surfaces this as
        // WANT_READ (it does not fold an already-received peer shutdown
        // into a zero-return the way an in-band close_notify does), so
        // consult the latched close state. The live bitmask cannot be
        // used here: some builds clear it on the very read that reaches
        // this branch, which is exactly why the latch exists.
        if (op == engine_op::read && received_close_notify_)
            return {engine_want::done, make_error_code(capy::error::eof), 0};

        // A write cannot make progress once the peer's close_notify has
        // been latched: the connection is closed, so parking on transport
        // input would wait for bytes that never arrive. Some builds accept
        // an application write after a completed close (queuing the byte);
        // others surface it as WANT_READ. Report the closed stream rather
        // than hang, flushing any control record the failed write queued.
        if (op == engine_op::write && received_close_notify_)
            return {
                pending_output() > 0 ? engine_want::output_then_done
                                     : engine_want::done,
                make_error_code(capy::error::eof), 0};

        return {
            pending_output() > 0 ? engine_want::output_then_retry
                                 : engine_want::input,
            {},
            0};
    }

    if (transfer && is_zero_return_error(err))
    {
        // A received close_notify is an announced close: report eof,
        // unlike the terminal branch below, which surfaces the raw
        // library code. It queues no output, so a plain done skips
        // the flush.
        return {engine_want::done, make_error_code(capy::error::eof), 0};
    }

    // Terminal (handshake ZERO_RETURN included): surface the library
    // code directly.
    return {
        pending_output() > 0 ? engine_want::output_then_done
                             : engine_want::done,
        std::error_code(err, wolfssl_category()), 0};
}

std::size_t
engine::put_input(unsigned char const* data, std::size_t len)
{
    auto const [dst, cap] = input_area();
    std::size_t const n   = (std::min)(cap, len);
    std::memcpy(dst, data, n);
    in_len_ += n;
    return n;
}

std::pair<unsigned char*, std::size_t>
engine::input_area()
{
    // Compact any partially consumed leftover to the front so the whole
    // remaining capacity is one contiguous run the transport can read
    // ciphertext directly into (no staging copy).
    if (in_pos_ == in_len_)
    {
        in_pos_ = 0;
        in_len_ = 0;
    }
    else if (in_pos_ > 0)
    {
        std::memmove(in_.data(), in_.data() + in_pos_, in_len_ - in_pos_);
        in_len_ -= in_pos_;
        in_pos_ = 0;
    }
    // Held input must arrive in full, though it outgrows the staging.
    if (hold_certificates_ && in_len_ == in_.size() &&
        in_.size() < max_held_input)
        in_.resize((std::min)(in_.size() * 2, max_held_input));
    return {
        reinterpret_cast<unsigned char*>(in_.data()) + in_len_,
        in_.size() - in_len_};
}

void
engine::input_committed(std::size_t n)
{
    in_len_ += n;
}

std::size_t
engine::pending_output() const
{
    return out_len_;
}

std::size_t
engine::get_output(unsigned char* data, std::size_t len)
{
    std::size_t const n = (std::min)(len, out_len_);
    std::memcpy(data, out_.data(), n);
    std::memmove(out_.data(), out_.data() + n, out_len_ - n);
    out_len_ -= n;
    return n;
}

bool
engine::received_shutdown() const
{
    // WOLFSSL_SENT_SHUTDOWN is excluded: it latches as soon as our own
    // close_notify is queued, which happens on every local shutdown()
    // call regardless of what the peer ever sends. Only the received
    // bit reflects whether the peer's close_notify actually arrived.
    // The latch matters too: some wolfSSL builds clear the shutdown
    // bitmask on a read that follows a completed close, and without it
    // an announced close would be misreported as truncation.
    return received_close_notify_ ||
        (wolfSSL_get_shutdown(ssl_) & WOLFSSL_RECEIVED_SHUTDOWN) != 0;
}

} // namespace wolfssl

} // namespace detail

} // namespace boost::corosio
