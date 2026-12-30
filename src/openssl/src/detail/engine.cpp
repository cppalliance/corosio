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

// openssl_category and openssl_supports_ocsp are declared alongside the
// public stream class
#include <boost/corosio/openssl_stream.hpp>
#include <boost/capy/error.hpp>

// Internal context implementation
#include "src/tls/detail/context_impl.hpp"

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/bio.h>
#ifndef OPENSSL_NO_OCSP
#include <openssl/ocsp.h>
#endif
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pkcs12.h>
#ifndef OPENSSL_NO_OCSP
#include <openssl/rsa.h>
#endif

// OCSP_id_cmp takes pointers to const since 1.1.1c.
#if OPENSSL_VERSION_NUMBER < 0x1010103fL
#error "corosio's OpenSSL backend requires OpenSSL 1.1.1c or later"
#endif

#include <cstring>
#include <ctime>
#include <memory>
#include <tuple>
#include <vector>

namespace boost::corosio {

namespace {

inline SSL_METHOD const*
tls_method_compat() noexcept
{
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    return TLS_method();
#else
    return SSLv23_method();
#endif
}

inline bool
apply_hostname_verification(SSL* ssl, std::string const& hostname)
{
    // Reject embedded NUL bytes before handing hostname to NUL-terminated
    // OpenSSL C-string APIs so length-aware checks and verification agree.
    if (hostname.find('\0') != std::string::npos)
        return false;

    // SSL_clear retains a previously applied name; an empty hostname
    // must clear SNI and the verify-param host or a reset stream
    // would leak the old peer's name into the next handshake
    char const* name = hostname.empty() ? nullptr : hostname.c_str();

    // RFC 6066 excludes IP literals from SNI, and a literal must match
    // the certificate's iPAddress entries rather than its DNS names.
    // The unused field is cleared so a reset stream cannot carry the
    // previous target's matching rule.
    bool const is_ip     = name && detail::is_ip_literal(hostname);
    char const* dns_name = is_ip ? nullptr : name;

    if (SSL_set_tlsext_host_name(ssl, dns_name) != 1)
        return false;

    auto* param = SSL_get0_param(ssl);
    if (!param)
        return name == nullptr;

    if (X509_VERIFY_PARAM_set1_host(param, dns_name, 0) != 1)
        return false;
    if (is_ip)
        return X509_VERIFY_PARAM_set1_ip_asc(param, name) == 1;
    return X509_VERIFY_PARAM_set1_ip(param, nullptr, 0) == 1;
}

// Map a portable protocol version to the OpenSSL version constant.
inline int
openssl_proto_version(tls_version v) noexcept
{
    return v == tls_version::tls_1_3 ? TLS1_3_VERSION : TLS1_2_VERSION;
}

// Encode a protocol list into ALPN wire format: each entry is a
// one-byte length followed by that many bytes. Entries longer than 255
// bytes are skipped (invalid per RFC 7301).
inline std::string
build_alpn_wire(std::vector<std::string> const& protocols)
{
    std::string wire;
    for (auto const& p : protocols)
    {
        if (p.empty() ||
            p.size() > 255) // LCOV_EXCL_LINE set_alpn validates eagerly
            continue;       // LCOV_EXCL_LINE set_alpn validates eagerly
        wire.push_back(static_cast<char>(p.size()));
        wire.append(p);
    }
    return wire;
}

class openssl_category_impl final : public std::error_category
{
    char const* name() const noexcept override
    {
        return "corosio.openssl";
    }

    std::string message(int value) const override
    {
        char buf[256];
        ::ERR_error_string_n(
            static_cast<unsigned long>(value), buf, sizeof(buf));
        return buf;
    }
};

// Convert a packed OpenSSL error (from ERR_get_error) into an error_code.
// Codes from the ERR_LIB_SYS library carry a genuine errno reason and are
// reported with the system category; everything else uses openssl_category.
inline std::error_code
make_openssl_error(unsigned long err) noexcept
{
    if (ERR_GET_LIB(err) == ERR_LIB_SYS)
        return std::error_code(
            static_cast<int>(ERR_GET_REASON(err)), std::system_category());
    return std::error_code(static_cast<int>(err), openssl_category());
}

// Maps a terminal engine failure (any path that isn't WANT_READ/WANT_WRITE/
// ZERO_RETURN) to an error_code. SYSCALL and a bare SSL_ERROR_SSL both leave
// the queue empty when the transport simply vanished rather than reporting
// a protocol failure; make_openssl_error(0) is falsy, which would otherwise
// turn that vanished transport into a false success, so an empty queue maps
// to stream_truncated instead.
inline std::error_code
map_openssl_fatal() noexcept
{
    unsigned long ssl_err = ERR_get_error();
    if (ssl_err == 0)
        return make_error_code(capy::error::stream_truncated);
    return make_openssl_error(ssl_err);
}

} // namespace

std::error_category const&
openssl_category() noexcept
{
    static openssl_category_impl instance;
    return instance;
}

bool
openssl_supports_ocsp([[maybe_unused]] tls_role role) noexcept
{
#ifndef OPENSSL_NO_OCSP
    // Over TLS 1.3, a 3.6.0 server also staples an empty response to each
    // intermediate, which some clients reject. Check the library loaded at
    // run time. The shift drops the release status in the low four bits.
    constexpr unsigned long openssl_3_6_0 = 0x30600000UL >> 4;
    return role == tls_role::client ||
        (OpenSSL_version_num() >> 4) != openssl_3_6_0;
#else
    return false;
#endif
}

//
// Native context caching
//

namespace detail {

static int
sni_ctx_data_index() noexcept
{
    static int const idx =
        SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
}

static int
password_callback(char* buf, int size, int rwflag, void* userdata)
{
    auto* cd = static_cast<tls_context_data const*>(userdata);
    if (!cd ||
        !cd->password_callback) // LCOV_EXCL_LINE installed only with a callback
        return 0;               // LCOV_EXCL_LINE installed only with a callback

    tls_password_purpose purpose = (rwflag == 0)
        ? tls_password_purpose::for_reading
        : tls_password_purpose::for_writing;

    std::string password =
        cd->password_callback(static_cast<std::size_t>(size), purpose);

    std::size_t const cap = static_cast<std::size_t>(size);
    std::size_t const len = password.size() < cap ? password.size() : cap;
    password.copy(buf, len);
    secure_erase(password);
    return static_cast<int>(len);
}

// Trampoline installed via SSL_CTX_set_verify. Recovers the portable
// context data from the SSL_CTX ex_data (populated for every context)
// and applies, in order: the revocation policy's soft-fail downgrade,
// then the user's verify callback. Installed whenever a verify callback
// or a non-disabled revocation policy is configured.
static int
verify_callback_trampoline(int preverified, X509_STORE_CTX* store_ctx)
{
    SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(
        store_ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
    if (!ssl)               // LCOV_EXCL_LINE ex-data set before verify runs
        return preverified; // LCOV_EXCL_LINE ex-data set before verify runs

    auto* cd = static_cast<tls_context_data const*>(
        SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), sni_ctx_data_index()));
    if (!cd)                // LCOV_EXCL_LINE set at context build
        return preverified; // LCOV_EXCL_LINE set at context build

    bool ok = preverified != 0;

    // A self-signed trust anchor has no issuer to revoke it, so a CRL
    // for it is never required.
    if (!ok &&
        X509_STORE_CTX_get_error(store_ctx) == X509_V_ERR_UNABLE_TO_GET_CRL)
    {
        X509* cert = X509_STORE_CTX_get_current_cert(store_ctx);
        if (cert && X509_check_issued(cert, cert) == X509_V_OK)
        {
            X509_STORE_CTX_set_error(store_ctx, X509_V_OK);
            ok = true;
        }
    }

    // Soft-fail revocation: accept certificates whose revocation status
    // could not be determined (missing/expired CRL), but never downgrade
    // an actual revocation. hard_fail leaves every CRL error fatal.
    if (!ok && cd->revocation == tls_revocation_policy::soft_fail)
    {
        int const err = X509_STORE_CTX_get_error(store_ctx);
        if (err == X509_V_ERR_UNABLE_TO_GET_CRL ||
            err == X509_V_ERR_UNABLE_TO_GET_CRL_ISSUER ||
            err == X509_V_ERR_CRL_HAS_EXPIRED ||
            err == X509_V_ERR_CRL_NOT_YET_VALID)
            ok = true;
    }

    if (cd->verify_callback)
    {
        // Expose the current certificate's DER so the callback can inspect
        // it portably. i2d_X509 allocates; free it after the callback.
        X509* cert         = X509_STORE_CTX_get_current_cert(store_ctx);
        unsigned char* der = nullptr;
        int der_len        = cert ? i2d_X509(cert, &der) : 0;

        verify_context vc(
            store_ctx, der, der_len > 0 ? static_cast<std::size_t>(der_len) : 0,
            X509_STORE_CTX_get_error_depth(store_ctx));
        ok = cd->verify_callback(ok, vc);

        if (der)
            OPENSSL_free(der);
    }

    return ok ? 1 : 0;
}

// Server-side ALPN selection. Chooses the server's most-preferred
// protocol that the client also offered. On no overlap it sends a fatal
// no_application_protocol alert (RFC 7301 §3.2).
//
// `arg` points at the native context's build-time snapshot of the server
// preference list (a std::vector<std::string>), so client offer and server
// selection are both taken from the same immutable snapshot.
//
// The selected protocol pointer must stay valid until the callback runs
// again, so we point *out into the client list `in` (OpenSSL keeps it
// valid for the connection) rather than into a local buffer.
static int
alpn_select_cb(
    SSL* /* ssl */,
    unsigned char const** out,
    unsigned char* outlen,
    unsigned char const* in,
    unsigned int inlen,
    void* arg)
{
    auto const* prefs = static_cast<std::vector<std::string> const*>(arg);
    if (!prefs ||
        prefs->empty()) // LCOV_EXCL_LINE installed only with a non-empty list
        return SSL_TLSEXT_ERR_NOACK; // LCOV_EXCL_LINE installed only with a non-empty list

    // Server preference order wins: for each server protocol, look for a
    // matching entry in the client's offered list.
    for (auto const& pref : *prefs)
    {
        for (unsigned int i = 0; i + 1 <= inlen;)
        {
            unsigned int len = in[i];
            if (i + 1 + len > inlen)
                break; // malformed
            if (len == pref.size() &&
                std::memcmp(in + i + 1, pref.data(), len) == 0)
            {
                *out    = in + i + 1;
                *outlen = static_cast<unsigned char>(len);
                return SSL_TLSEXT_ERR_OK;
            }
            i += 1 + len;
        }
    }

    // The server supports ALPN but shares no protocol with the client.
    // RFC 7301 §3.2: fail the handshake with a fatal alert.
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static int
sni_callback(SSL* ssl, int* /* alert */, void* /* arg */)
{
    // OpenSSL also calls this when a client parses the server's
    // server_name acknowledgement; the hook is server-side only.
    if (!SSL_is_server(ssl))
        return SSL_TLSEXT_ERR_OK;

    char const* servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!servername)
        return SSL_TLSEXT_ERR_NOACK;

    SSL_CTX* ctx = SSL_get_SSL_CTX(ssl);
    auto* cd     = static_cast<tls_context_data const*>(
        SSL_CTX_get_ex_data(ctx, sni_ctx_data_index()));

    if (cd && cd->servername_callback)
    {
        if (!cd->servername_callback(servername))
            return SSL_TLSEXT_ERR_ALERT_FATAL;
    }

    return SSL_TLSEXT_ERR_OK;
}

#ifndef OPENSSL_NO_OCSP
// Whether `cand` is a CA that issued `leaf`. OpenSSL verifies a staple's
// signer as an end entity, so nothing else checks that it is a CA.
static bool
issued(X509* cand, X509* leaf)
{
    return cand != leaf && X509_check_ca(cand) != 0 &&
        X509_check_issued(cand, leaf) == X509_V_OK &&
        X509_verify(leaf, X509_get0_pubkey(cand)) == 1;
}

// The certificates that issued `leaf`, trust anchors first. There may be
// several, such as a cross-signed copy that does not chain to an anchor.
// The caller owns the stack and its references.
static STACK_OF(X509)*
find_issuers(X509* leaf, STACK_OF(X509)* peer_chain, X509_STORE* store)
{
    X509_STORE_CTX* sctx    = X509_STORE_CTX_new();
    STACK_OF(X509)* anchors = sctx &&
            X509_STORE_CTX_init(sctx, store, leaf, nullptr) == 1
        ? X509_STORE_CTX_get1_certs(sctx, X509_get_issuer_name(leaf))
        : nullptr;
    STACK_OF(X509)* issuers = sk_X509_new_null();
    bool ok                 = issuers != nullptr;
    for (STACK_OF(X509)* from : {anchors, peer_chain})
        for (int i = 0; ok && i < sk_X509_num(from); ++i)
        {
            X509* cand = sk_X509_value(from, i);
            if (!issued(cand, leaf))
                continue;
            ok = X509_up_ref(cand) == 1;
            if (ok && sk_X509_push(issuers, cand) <= 0)
            {
                X509_free(cand);
                ok = false;
            }
        }
    sk_X509_pop_free(anchors, X509_free);
    X509_STORE_CTX_free(sctx);
    if (!ok)
    {
        sk_X509_pop_free(issuers, X509_free);
        return nullptr;
    }
    return issuers;
}

static ASN1_OBJECT*
certid_hash(OCSP_SINGLERESP* single)
{
    ASN1_OBJECT* md_oid = nullptr;
    OCSP_id_get0_info(
        nullptr, &md_oid, nullptr, nullptr,
        const_cast<OCSP_CERTID*>(OCSP_SINGLERESP_get0_id(single)));
    return md_oid;
}

// Whether `bs` reports `leaf` good and is current. It may hold several
// statuses for the leaf, under different hashes, and each must be good.
static bool
leaf_is_good(OCSP_BASICRESP* bs, X509* leaf, X509* issuer)
{
    bool found = false;
    for (int i = 0; i < OCSP_resp_count(bs); ++i)
    {
        OCSP_SINGLERESP* single = OCSP_resp_get0(bs, i);
        ASN1_OBJECT* md_oid     = certid_hash(single);

        EVP_MD const* md = md_oid ? EVP_get_digestbyobj(md_oid) : nullptr;
        OCSP_CERTID* id  = md ? OCSP_cert_to_id(md, leaf, issuer) : nullptr;
        // An entry that cannot be matched might be the leaf's.
        if (!id)
            return false;
        bool const mine =
            OCSP_id_cmp(id, OCSP_SINGLERESP_get0_id(single)) == 0;
        OCSP_CERTID_free(id);
        if (!mine)
            continue;
        ASN1_GENERALIZEDTIME* this_up = nullptr;
        ASN1_GENERALIZEDTIME* next_up = nullptr;
        // A response without a nextUpdate never expires, so refuse it.
        constexpr long clock_skew_seconds = 300;
        if (OCSP_single_get0_status(
                single, nullptr, nullptr, &this_up, &next_up) !=
                V_OCSP_CERTSTATUS_GOOD ||
            !next_up ||
            OCSP_check_validity(
                this_up, next_up, clock_skew_seconds, -1) != 1)
            return false;
        found = true;
    }
    return found;
}

// Sets `md_nid` to NID_undef for an algorithm without a separate digest,
// such as Ed25519. Returns false for an unknown algorithm.
static bool
signature_digest(OCSP_BASICRESP* bs, int& md_nid)
{
    X509_ALGOR const* alg  = OCSP_resp_get0_tbs_sigalg(bs);
    ASN1_OBJECT const* oid = nullptr;
    int param_type         = V_ASN1_UNDEF;
    void const* param      = nullptr;
    X509_ALGOR_get0(&oid, &param_type, &param, alg);
    int const sig_nid = OBJ_obj2nid(oid);
    if (!OBJ_find_sigid_algs(sig_nid, &md_nid, nullptr))
        return false;
    if (sig_nid != NID_rsassaPss)
        return true;

    // RSA-PSS names its digest in the parameters. The default is SHA-1.
    if (param_type != V_ASN1_SEQUENCE)
        return false;
    auto* pss = static_cast<RSA_PSS_PARAMS*>(ASN1_item_unpack(
        static_cast<ASN1_STRING const*>(param),
        ASN1_ITEM_rptr(RSA_PSS_PARAMS)));
    if (!pss)
        return false;
    md_nid = NID_sha1;
    if (pss->hashAlgorithm)
    {
        X509_ALGOR_get0(&oid, nullptr, nullptr, pss->hashAlgorithm);
        md_nid = OBJ_obj2nid(oid);
    }
    RSA_PSS_PARAMS_free(pss);
    return md_nid != NID_undef;
}

// Whether the response's signature meets the connection's security level,
// which OCSP_basic_verify does not check. `certs` must be the ones passed
// to OCSP_basic_verify, so that both find the same signer.
static bool
signature_is_strong(
    SSL* ssl, OCSP_BASICRESP* bs, STACK_OF(X509)* certs, X509* issuer)
{
    // Like OpenSSL's ssl_security(), pass no SSL_CTX for a connection's check.
    auto allowed = [ssl](int op, int bits, int nid, X509* cert) {
        return SSL_get_security_callback(ssl)(
                   ssl, nullptr, op, bits, nid, cert,
                   SSL_get0_security_ex_data(ssl)) != 0;
    };

    X509* signer = nullptr;
    int md_nid   = NID_undef;
    if (OCSP_resp_get0_signer(bs, &signer, certs) != 1 ||
        !signature_digest(bs, md_nid))
        return false;

    if (md_nid != NID_undef)
    {
        EVP_MD const* md = EVP_get_digestbynid(md_nid);
        if (!md)
            return false;
        // OpenSSL 3 rates certificate digests by these strengths.
        int const bits = md_nid == NID_md5 ? 39
            : md_nid == NID_sha1           ? 63
                                           : EVP_MD_size(md) * 4;
        if (!allowed(SSL_SECOP_PEER_CA_MD, bits, md_nid, nullptr))
            return false;
    }

    EVP_PKEY* key = X509_get0_pubkey(signer);
    if (!key ||
        !allowed(
            SSL_SECOP_PEER_EE_KEY, EVP_PKEY_security_bits(key), 0, signer))
        return false;

    // The handshake checks the issuer's own certificate with the leaf's
    // chain, but it never sees a responder's.
    if (signer == issuer)
        return true;
    int cert_md   = NID_undef;
    int cert_bits = -1;
    return X509_get_signature_info(
               signer, &cert_md, nullptr, &cert_bits, nullptr) == 1 &&
        allowed(SSL_SECOP_PEER_CA_MD, cert_bits, cert_md, signer);
}

static bool
staple_is_valid(SSL* ssl)
{
    unsigned char const* der = nullptr;
    long const der_len =
        SSL_get_tlsext_status_ocsp_resp(ssl, static_cast<void*>(&der));
    STACK_OF(X509)* chain    = SSL_get_peer_cert_chain(ssl);
    if (der_len <= 0 || !der || sk_X509_num(chain) <= 0)
        return false;
    X509* leaf = sk_X509_value(chain, 0); // the client's chain starts there

    OCSP_RESPONSE* resp = d2i_OCSP_RESPONSE(nullptr, &der, der_len);
    OCSP_BASICRESP* bs  = resp &&
            OCSP_response_status(resp) == OCSP_RESPONSE_STATUS_SUCCESSFUL
         ? OCSP_response_get1_basic(resp)
         : nullptr;
    X509_STORE* store = SSL_CTX_get_cert_store(SSL_get_SSL_CTX(ssl));
    STACK_OF(X509)* issuers =
        bs ? find_issuers(leaf, chain, store) : nullptr;

    // OCSP_basic_verify does not look for the signer in the store, and takes
    // the first match, so put the issuer in front. With OCSP_NOEXPLICIT, a
    // root that the store trusts for OCSP signing cannot sign for others.
    bool good = false;
    for (int i = 0; !good && i < sk_X509_num(issuers); ++i)
    {
        X509* issuer          = sk_X509_value(issuers, i);
        STACK_OF(X509)* certs = sk_X509_dup(chain);
        // sk_X509_insert returns the new number of elements, or 0 on failure.
        good = certs && sk_X509_insert(certs, issuer, 0) > 0 &&
            OCSP_basic_verify(bs, certs, store, OCSP_NOEXPLICIT) > 0 &&
            signature_is_strong(ssl, bs, certs, issuer) &&
            leaf_is_good(bs, leaf, issuer);
        sk_X509_free(certs);
    }

    sk_X509_pop_free(issuers, X509_free);
    OCSP_BASICRESP_free(bs);
    OCSP_RESPONSE_free(resp);
    return good;
}

// Staple a copy of the response, which OpenSSL frees with the session.
static int
give_staple(SSL* ssl, std::string const& staple)
{
    auto* copy = static_cast<unsigned char*>(
        OPENSSL_memdup(staple.data(), staple.size()));
    if (!copy)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    // Avoid SSL_set0_tlsext_status_ocsp_resp_ex, new in 3.6. With 3.6
    // headers, freeing its stack of responses needs OPENSSL_sk_set_thunks,
    // so the program would not start with an older library.
    if (SSL_set_tlsext_status_ocsp_resp(
            ssl, copy, static_cast<long>(staple.size())) != 1)
    {
        OPENSSL_free(copy);
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    return SSL_TLSEXT_ERR_OK;
}

// Serves both roles, which share one SSL_CTX. `arg` is the response that a
// server staples, or null.
static int
ocsp_status_callback(SSL* ssl, void* arg)
{
    // Either role may queue errors and still succeed. Drop them, because
    // SSL_get_error would read them as a failed handshake.
    ERR_set_mark();
    int result;
    if (!SSL_is_server(ssl))
        // OpenSSL calls this only if prepare() asked for a staple. The
        // server staples to its certificate, which it does not send when it
        // resumes a session; the original handshake checked the staple.
        result = SSL_session_reused(ssl) || staple_is_valid(ssl) ? 1 : 0;
    else if (arg)
        result = give_staple(ssl, *static_cast<std::string const*>(arg));
    else
        result = SSL_TLSEXT_ERR_NOACK;
    ERR_pop_to_mark();
    return result;
}
#endif

// Make a resumed client's new TLS 1.3 ticket expire when its first one does.
//
// A server does not check the certificate of a client that resumes. OpenSSL
// gives each new ticket a new lifetime, so that client could resume without
// end. RFC 8446 section 4.6.1 recommends a limit.
static int
session_ticket_callback(SSL* ssl, void* /* arg */)
{
    // A TLS 1.2 session keeps its lifetime. It can also be in the session
    // cache, where other connections use it, so do not write to it.
    if (SSL_version(ssl) != TLS1_3_VERSION)
        return 1;

    // The first ticket carries its expiry, which OpenSSL copies to the new
    // session of each connection that resumes.
    SSL_SESSION* const session = SSL_get0_session(ssl);
    std::time_t const now      = std::time(nullptr);
    std::time_t expiry         = now + SSL_SESSION_get_timeout(session);
    void* data                 = nullptr;
    std::size_t size           = 0;
    std::ignore = SSL_SESSION_get0_ticket_appdata(session, &data, &size);
    if (size != sizeof(expiry))
        return SSL_SESSION_set1_ticket_appdata(
            session, &expiry, sizeof(expiry));

    std::memcpy(&expiry, data, sizeof(expiry));
    if (expiry > now)
        return SSL_SESSION_set_timeout(
                   session, static_cast<long>(expiry - now)) == 1;

    // The first ticket expired during this handshake. OpenSSL cannot send a
    // timeout of 0, so have the server decline the new ticket for its context.
    static constexpr unsigned char expired[] = "expired";
    return SSL_SESSION_set1_id_context(session, expired, sizeof(expired));
}

class openssl_native_context : public native_context_base
{
public:
    SSL_CTX* ctx_;
    tls_context_data const* cd_;
    // Set when a requested configuration could not be applied: an inverted
    // protocol window (min > max), a cipher list / suite the library
    // rejected, a protocol-version bound that would not set, or a CRL that
    // parsed as neither PEM nor DER. Silently proceeding would negotiate an
    // unexpected version, ignore the requested ciphers, or weaken revocation
    // (fail-open under soft_fail), so do_handshake refuses the handshake.
    bool setup_failed_ = false;
    // ALPN offer in wire format (length-prefixed), encoded once from the
    // immutable protocol list. The client sets it per-SSL each handshake;
    // caching it here avoids re-encoding and re-allocating per connection.
    std::string alpn_wire_;
    // Server preference snapshot, captured at build time so the select
    // callback matches against the same immutable list the client offers
    // from (see alpn_select_cb). Its address is handed to OpenSSL as the
    // callback arg, so it must outlive the SSL_CTX (it does — same object).
    std::vector<std::string> alpn_snapshot_;

    explicit openssl_native_context(tls_context_data const& cd)
        : ctx_(nullptr)
        , cd_(&cd)
    {
        ctx_ = SSL_CTX_new(tls_method_compat());
        if (!ctx_)
            return;

        if (!SSL_CTX_set_ex_data(
                ctx_, sni_ctx_data_index(),
                const_cast<tls_context_data*>(&cd)))
            setup_failed_ = true; // LCOV_EXCL_LINE allocation failure

        if (cd.servername_callback)
            SSL_CTX_set_tlsext_servername_callback(ctx_, sni_callback);

#ifndef OPENSSL_NO_OCSP
        SSL_CTX_set_tlsext_status_cb(ctx_, ocsp_status_callback);
        SSL_CTX_set_tlsext_status_arg(
            ctx_,
            cd.ocsp_staple.empty() ? nullptr
                                   : const_cast<std::string*>(&cd.ocsp_staple));
#endif

        // ALPN server-side selection. The callback only fires when this
        // context is used as a server; the client offer (encoded once here)
        // is set per-SSL from alpn_wire_. Snapshot the preference list so the
        // callback and the client offer share one immutable source.
        if (!cd.alpn_protocols.empty())
        {
            alpn_snapshot_ = cd.alpn_protocols;
            SSL_CTX_set_alpn_select_cb(ctx_, alpn_select_cb, &alpn_snapshot_);
            alpn_wire_ = build_alpn_wire(cd.alpn_protocols);
        }

        SSL_CTX_set_mode(ctx_, SSL_MODE_ENABLE_PARTIAL_WRITE);
        SSL_CTX_set_mode(ctx_, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#if defined(SSL_MODE_RELEASE_BUFFERS)
        SSL_CTX_set_mode(ctx_, SSL_MODE_RELEASE_BUFFERS);
#endif

        // Enforce the configured protocol version window (role-agnostic).
        // An inverted window (min > max) admits no protocol; fail closed
        // rather than silently negotiate an unexpected version.
        if (cd.min_version > cd.max_version)
            setup_failed_ = true;
        if (!SSL_CTX_set_min_proto_version(
                ctx_, openssl_proto_version(cd.min_version)))
            setup_failed_ = true;
        if (!SSL_CTX_set_max_proto_version(
                ctx_, openssl_proto_version(cd.max_version)))
            setup_failed_ = true;

        int verify_mode_flag = SSL_VERIFY_NONE;
        if (cd.verification_mode == tls_verify_mode::peer)
            verify_mode_flag = SSL_VERIFY_PEER;
        else if (cd.verification_mode == tls_verify_mode::require_peer)
            verify_mode_flag =
                SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT;
        // The trampoline runs the revocation soft-fail downgrade and the
        // user callback, so install it if either is configured.
        bool const need_trampoline = cd.verify_callback ||
            cd.revocation != tls_revocation_policy::disabled;
        SSL_CTX_set_verify(
            ctx_, verify_mode_flag,
            need_trampoline ? &verify_callback_trampoline : nullptr);

        // A server that verifies its clients needs an ID context, or it fails
        // any client that offers a session. All contexts can share one, as
        // each SSL_CTX has its own session cache and ticket keys.
        static constexpr unsigned char session_id_context[] = "corosio";
        if (!SSL_CTX_set_session_id_context(
                ctx_, session_id_context, sizeof(session_id_context)))
            setup_failed_ = true; // LCOV_EXCL_LINE the ID is short enough
        SSL_CTX_set_session_ticket_cb(
            ctx_, &session_ticket_callback, nullptr, nullptr);

        // PKCS#12 bundle: decode cert + key + chain directly into the
        // context. This is an alternative credential source; the PEM/DER
        // fields below are only consulted when no bundle is supplied.
        if (!cd.pkcs12_data.empty())
        {
            // A bundle that fails to decode or parse (wrong passphrase,
            // malformed) must not leave the context silently credential-less:
            // a client using PKCS#12 for mTLS would then fail open against a
            // verify_mode::peer server. Fail closed like every other setup
            // error.
            BIO* bio = BIO_new_mem_buf(
                cd.pkcs12_data.data(), static_cast<int>(cd.pkcs12_data.size()));
            if (!bio)
                setup_failed_ = true;
            else
            {
                PKCS12* p12 = d2i_PKCS12_bio(bio, nullptr);
                if (!p12)
                    setup_failed_ = true;
                else
                {
                    EVP_PKEY* pkey        = nullptr;
                    X509* cert            = nullptr;
                    STACK_OF(X509)* chain = nullptr;
                    if (PKCS12_parse(
                            p12, cd.pkcs12_password.c_str(), &pkey, &cert,
                            &chain))
                    {
                        if (cert && !SSL_CTX_use_certificate(ctx_, cert))
                            setup_failed_ = true;
                        if (pkey && !SSL_CTX_use_PrivateKey(ctx_, pkey))
                            setup_failed_ = true;
                        if (cert && pkey && !SSL_CTX_check_private_key(ctx_))
                            setup_failed_ = true;
                        if (chain)
                            for (int i = 0; i < sk_X509_num(chain); ++i)
                            {
                                // add_extra_chain_cert takes ownership of the
                                // dup only on success; free it (and fail
                                // closed) otherwise so a partial chain isn't
                                // sent silently.
                                X509* dup = X509_dup(sk_X509_value(chain, i));
                                if (!dup ||
                                    !SSL_CTX_add_extra_chain_cert(ctx_, dup))
                                {
                                    X509_free(dup);
                                    setup_failed_ = true;
                                }
                            }
                    }
                    else
                        setup_failed_ = true;
                    EVP_PKEY_free(pkey);
                    X509_free(cert);
                    if (chain)
                        sk_X509_pop_free(chain, X509_free);
                    PKCS12_free(p12);
                }
                ERR_clear_error();
                BIO_free(bio);
            }
        }

        if (cd.pkcs12_data.empty() && !cd.entity_certificate.empty())
        {
            // An entity certificate that fails to parse must not pass
            // silently: the handshake would run without the identity the
            // caller configured and fail remotely instead of at setup.
            BIO* bio = BIO_new_mem_buf(
                cd.entity_certificate.data(),
                static_cast<int>(cd.entity_certificate.size()));
            if (bio)
            {
                X509* cert = nullptr;
                if (cd.entity_cert_format == tls_file_format::pem)
                    cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
                else
                    cert = d2i_X509_bio(bio, nullptr);
                if (cert)
                {
                    if (!SSL_CTX_use_certificate(ctx_, cert))
                        setup_failed_ = true;
                    X509_free(cert);
                }
                else
                {
                    setup_failed_ = true;
                }
                ERR_clear_error();
                BIO_free(bio);
            }
            else
            {
                setup_failed_ = true;
            }
        }

        if (cd.pkcs12_data.empty() && !cd.certificate_chain.empty())
        {
            BIO* bio = BIO_new_mem_buf(
                cd.certificate_chain.data(),
                static_cast<int>(cd.certificate_chain.size()));
            if (bio)
            {
                X509* entity =
                    PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
                if (entity)
                {
                    if (!SSL_CTX_use_certificate(ctx_, entity))
                        setup_failed_ = true;
                    X509_free(entity);

                    X509* cert;
                    while ((cert = PEM_read_bio_X509(
                                bio, nullptr, nullptr, nullptr)) != nullptr)
                    {
                        // SSL_CTX_add_extra_chain_cert takes ownership
                        // only on success.
                        if (!SSL_CTX_add_extra_chain_cert(ctx_, cert))
                        {
                            X509_free(cert);
                            setup_failed_ = true;
                        }
                    }
                    unsigned long const err = ERR_peek_last_error();
                    if (err != 0 &&
                        (ERR_GET_LIB(err) != ERR_LIB_PEM ||
                         ERR_GET_REASON(err) != PEM_R_NO_START_LINE))
                        setup_failed_ = true;
                }
                else
                {
                    setup_failed_ = true;
                }
                ERR_clear_error();
                BIO_free(bio);
            }
            else
            {
                setup_failed_ = true;
            }
        }

        if (cd.pkcs12_data.empty() && !cd.private_key.empty())
        {
            BIO* bio = BIO_new_mem_buf(
                cd.private_key.data(), static_cast<int>(cd.private_key.size()));
            if (bio)
            {
                EVP_PKEY* pkey = nullptr;
                if (cd.private_key_format == tls_file_format::pem)
                {
                    if (cd.password_callback)
                        pkey = PEM_read_bio_PrivateKey(
                            bio, nullptr, password_callback,
                            const_cast<tls_context_data*>(&cd));
                    else
                        pkey = PEM_read_bio_PrivateKey(
                            bio, nullptr, nullptr, nullptr);
                }
                else
                    pkey = d2i_PrivateKey_bio(bio, nullptr);
                // A key that fails to parse or decrypt (wrong or missing
                // password) must fail setup, not surface later as an
                // inexplicable handshake error.
                if (pkey)
                {
                    if (!SSL_CTX_use_PrivateKey(ctx_, pkey))
                        setup_failed_ = true;
                    EVP_PKEY_free(pkey);
                }
                else
                {
                    setup_failed_ = true;
                }
                BIO_free(bio);
                ERR_clear_error();
            }
            else
            {
                setup_failed_ = true;
            }
        }

        if (cd.pkcs12_data.empty() &&
            (!cd.entity_certificate.empty() || !cd.certificate_chain.empty()) &&
            !cd.private_key.empty())
        {
            if (!SSL_CTX_check_private_key(ctx_))
                setup_failed_ = true;
            ERR_clear_error();
        }

        X509_STORE* store = SSL_CTX_get_cert_store(ctx_);
        for (auto const& ca : cd.ca_certificates)
        {
            // A trust anchor that fails to parse or add must not pass
            // silently: the store would verify against fewer anchors than
            // requested and reject a legitimate peer as untrusted. Fail
            // closed instead, tolerating only a duplicate the store already
            // holds. An entry may hold a bundle; it ends cleanly only when
            // no further PEM block follows at least one certificate.
            BIO* bio = BIO_new_mem_buf(ca.data(), static_cast<int>(ca.size()));
            if (!bio)
            {
                setup_failed_ = true;
                continue;
            }
            for (bool added = false;; added = true)
            {
                X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
                if (!cert)
                {
                    unsigned long const err = ERR_peek_last_error();
                    if (!added || ERR_GET_LIB(err) != ERR_LIB_PEM ||
                        ERR_GET_REASON(err) != PEM_R_NO_START_LINE)
                        setup_failed_ = true;
                    break;
                }
                if (X509_STORE_add_cert(store, cert) != 1 &&
                    ERR_GET_REASON(ERR_peek_last_error()) !=
                        X509_R_CERT_ALREADY_IN_HASH_TABLE)
                    setup_failed_ = true;
                X509_free(cert);
            }
            ERR_clear_error();
            BIO_free(bio);
        }

        // Trust anchors from the system store and explicit directories.
        // Failures leave the affected source unloaded rather than aborting
        // context creation; the error queue is cleared so it does not leak
        // into a later handshake.
        if (cd.use_default_verify_paths)
            SSL_CTX_set_default_verify_paths(ctx_);
        for (auto const& path : cd.verify_paths)
            SSL_CTX_load_verify_locations(ctx_, nullptr, path.c_str());
        ERR_clear_error();

        // Certificate revocation via CRLs. Load any supplied CRLs and, when
        // a revocation policy is active, check every certificate in the
        // chain: a revoked intermediate must not keep issuing trusted
        // certificates. soft_fail vs hard_fail is applied in the verify
        // trampoline.
        if (cd.revocation != tls_revocation_policy::disabled)
        {
            for (auto const& crl_data : cd.crls)
            {
                BIO* bio = BIO_new_mem_buf(
                    crl_data.data(), static_cast<int>(crl_data.size()));
                if (!bio)
                {
                    setup_failed_ = true;
                    continue;
                }
                auto add = [&](X509_CRL* crl) {
                    if (X509_STORE_add_crl(store, crl) != 1 &&
                        ERR_GET_REASON(ERR_peek_last_error()) !=
                            X509_R_CERT_ALREADY_IN_HASH_TABLE)
                        setup_failed_ = true;
                    X509_CRL_free(crl);
                };
                // Accept PEM or DER (the documented contract). A PEM entry
                // may hold a bundle, and every CRL in it is loaded: a
                // dropped one leaves its issuer's certificates "status
                // unknown", which soft_fail accepts even when revoked.
                bool added = false;
                while (X509_CRL* crl = PEM_read_bio_X509_CRL(
                           bio, nullptr, nullptr, nullptr))
                {
                    add(crl);
                    added = true;
                }
                if (added)
                {
                    unsigned long const err = ERR_peek_last_error();
                    if (ERR_GET_LIB(err) != ERR_LIB_PEM ||
                        ERR_GET_REASON(err) != PEM_R_NO_START_LINE)
                        setup_failed_ = true;
                }
                else
                {
                    BIO_reset(bio);
                    if (X509_CRL* crl = d2i_X509_CRL_bio(bio, nullptr))
                        add(crl);
                    else
                        // Neither PEM nor DER: fail closed rather than
                        // weaken revocation by dropping it.
                        setup_failed_ = true;
                }
                ERR_clear_error();
                BIO_free(bio);
            }
            // Set these on the context, not the store. OCSP_basic_verify
            // applies the store's flags to a staple's signer, which the
            // policy does not cover.
            X509_VERIFY_PARAM_set_flags(
                SSL_CTX_get0_param(ctx_),
                X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
            ERR_clear_error();
        }

        SSL_CTX_set_verify_depth(ctx_, cd.verify_depth);

        // Cipher configuration. TLS 1.2-and-below use the cipher list;
        // TLS 1.3 uses the separate ciphersuites API. The security level
        // is deliberately left at the library default: a weak cipher
        // string should fail loudly rather than be silently permitted via
        // a forced @SECLEVEL=0. Callers that genuinely need a lower level
        // can express it in the cipher string (e.g. "...:@SECLEVEL=0").
        // A cipher string the library rejects must not silently fall back to
        // the default suites; fail closed instead.
        if (!cd.ciphersuites.empty() &&
            !SSL_CTX_set_cipher_list(ctx_, cd.ciphersuites.c_str()))
            setup_failed_ = true;
        if (!cd.ciphersuites_tls13.empty() &&
            !SSL_CTX_set_ciphersuites(ctx_, cd.ciphersuites_tls13.c_str()))
            setup_failed_ = true;

        // Clear any errors pushed onto the thread-local queue during
        // context configuration so callers do not observe stale errors.
        ERR_clear_error();
    }

    ~openssl_native_context() override
    {
        if (ctx_)
            SSL_CTX_free(ctx_);
    }
};

inline openssl_native_context*
get_openssl_native_context(tls_context_data const& cd)
{
    static char key;
    auto* p = cd.find(&key, [&] { return new openssl_native_context(cd); });
    return static_cast<openssl_native_context*>(p);
}

//
// engine
//

namespace openssl {

engine::~engine()
{
    if (ext_bio_)
        BIO_free(ext_bio_);
    if (ssl_)
        SSL_free(ssl_);
}

std::error_code
engine::init(tls_context const& ctx)
{
    if (is_empty_tls_context(ctx))
        return std::make_error_code(std::errc::invalid_argument);
    auto& cd = get_tls_context_data(ctx);
    nc_      = get_openssl_native_context(cd);
    if (!nc_->ctx_)
    {
        // The cache retains a failed context build permanently (it
        // never retries), so a later construction can reach here
        // with an already-drained error queue; make_openssl_error(0)
        // is falsy and would let the caller treat this as success and
        // dereference a null ssl_ on first use. Report unconditionally
        // rather than trust ERR_get_error() to be nonzero.
        return std::make_error_code(std::errc::not_enough_memory);
    }

    ERR_clear_error();
    ssl_ = SSL_new(nc_->ctx_);
    if (!ssl_)
    {
        unsigned long err = ERR_get_error();
        return err ? make_openssl_error(err)
                   : std::make_error_code(std::errc::not_enough_memory);
    }

    BIO* int_bio = nullptr;
    if (!BIO_new_bio_pair(&int_bio, 0, &ext_bio_, 0))
    {
        unsigned long err = ERR_get_error();
        SSL_free(ssl_);
        ssl_ = nullptr;
        return err ? make_openssl_error(err)
                   : std::make_error_code(std::errc::not_enough_memory);
    }

    SSL_set_bio(ssl_, int_bio, int_bio);

    return {};
}

void
engine::reset()
{
    if (!ssl_)  // LCOV_EXCL_LINE reset() runs only on a used stream
        return; // LCOV_EXCL_LINE reset() runs only on a used stream

    // Preserves SSL* and BIO pair, releases session state
    if (SSL_clear(ssl_) != 1)
        clear_failed_ = true;

    // SSL_clear() retains the negotiated session so a subsequent
    // handshake on this SSL* can resume it. Resumed handshakes skip
    // certificate/hostname re-verification, which would let a changed
    // set_hostname() go unchecked after reset(); drop it to force a
    // full handshake. A failure leaves the old session resumable,
    // defeating that guarantee, so latch the same failure flag
    // SSL_clear() uses above.
    if (SSL_set_session(ssl_, nullptr) != 1)
        clear_failed_ = true;

    // Reset both halves of the BIO pair so neither unconsumed inbound
    // wire bytes (ext_bio_ -> int_bio) nor unsent outbound ciphertext
    // (int_bio -> ext_bio_) leak into the next session.
    if (ext_bio_)
        BIO_reset(ext_bio_);
    if (BIO* int_bio = SSL_get_rbio(ssl_))
        BIO_reset(int_bio);
}

bool
engine::context_setup_failed() const noexcept
{
    // Before the deferred init runs there is no native context to
    // judge; prepare() re-checks once it exists.
    return nc_ && nc_->setup_failed_;
}

std::error_code
engine::check_context() const noexcept
{
    if (context_setup_failed())
        return std::make_error_code(std::errc::invalid_argument);
    return {};
}

std::error_code
engine::check_session() const noexcept
{
    if (clear_failed_)
        return std::make_error_code(std::errc::invalid_argument);
    return {};
}

std::error_code
engine::prepare(
    tls_context const& ctx, tls_role role, std::string const& hostname)
{
    // Session creation is deferred from construction so a setup
    // failure reports through the handshake completion.
    if (!ssl_)
    {
        if (auto ec = init(ctx))
            return ec;
        // The driver's check_context gate ran before this init could
        // populate the native context; re-check so a rejected
        // configuration still fails closed on the first handshake.
        if (auto cec = check_context())
            return cec;
    }

    // The hostname applies to client handshakes only; a server
    // handshake clears any name left by a prior client-role
    // handshake so client certificates are never hostname-matched.
    std::string const no_name;
    if (!apply_hostname(role == tls_role::client ? hostname : no_name))
    {
        // Fail closed rather than handshake without the requested
        // name check.
        return std::make_error_code(std::errc::invalid_argument);
    }

    // Client offers its ALPN protocol list; the server selects via
    // the context callback. Role is only known here, so install the
    // offer per-session; fail closed rather than negotiate nothing
    // silently.
    if (role == tls_role::client && !apply_alpn_offer())
        return std::make_error_code(std::errc::invalid_argument);

    bool const wants_ocsp = role == tls_role::client
        ? nc_->cd_->require_ocsp_staple
        : !nc_->cd_->ocsp_staple.empty();
    if (wants_ocsp && !openssl_supports_ocsp(role))
        return std::make_error_code(std::errc::function_not_supported);

#ifndef OPENSSL_NO_OCSP
    // Set the request on every client handshake, because an earlier server
    // handshake leaves its peer's request in the session after a reset().
    constexpr int no_status_request = -1;
    if (role == tls_role::client)
    {
        STACK_OF(OCSP_RESPID)* ids     = nullptr;
        STACK_OF(X509_EXTENSION)* exts = nullptr;
        SSL_get_tlsext_status_ids(ssl_, static_cast<void*>(&ids));
        SSL_get_tlsext_status_exts(ssl_, static_cast<void*>(&exts));
        SSL_set_tlsext_status_ids(ssl_, nullptr); // does not free the old
        SSL_set_tlsext_status_exts(ssl_, nullptr);
        sk_OCSP_RESPID_pop_free(ids, OCSP_RESPID_free);
        sk_X509_EXTENSION_pop_free(exts, X509_EXTENSION_free);
        if (SSL_set_tlsext_status_type(
                ssl_,
                wants_ocsp ? TLSEXT_STATUSTYPE_ocsp : no_status_request) != 1)
            return std::make_error_code(std::errc::invalid_argument);
    }
#endif

    return {};
}

bool
engine::apply_hostname(std::string const& hostname)
{
    return apply_hostname_verification(ssl_, hostname);
}

bool
engine::apply_alpn_offer()
{
    if (nc_->alpn_wire_.empty())
        return true;

    // SSL_set_alpn_protos uses the inverted convention: 0 = success.
    // A non-zero return (allocation failure) means the offer was not
    // installed; the caller fails closed rather than negotiate nothing
    // silently.
    return SSL_set_alpn_protos(
               ssl_,
               reinterpret_cast<unsigned char const*>(nc_->alpn_wire_.data()),
               static_cast<unsigned int>(nc_->alpn_wire_.size())) == 0;
}

void
engine::capture_alpn(std::string& out) const
{
    unsigned char const* data = nullptr;
    unsigned int len          = 0;
    SSL_get0_alpn_selected(ssl_, &data, &len);
    if (data && len)
        out.assign(reinterpret_cast<char const*>(data), len);
}

std::shared_ptr<void>
engine::save_session() const
{
    SSL_SESSION* const session = SSL_get0_session(ssl_);
    if (!session || !SSL_SESSION_is_resumable(session))
        return {};
    // A copy, because OpenSSL makes the original unusable if its connection
    // ends without a close_notify.
    return std::shared_ptr<SSL_SESSION>(
        SSL_SESSION_dup(session), &SSL_SESSION_free);
}

void
engine::offer_session(void* session)
{
    // A copy again, so that this connection cannot make the saved session
    // unusable in turn.
    SSL_SESSION* const copy =
        SSL_SESSION_dup(static_cast<SSL_SESSION*>(session));
    std::ignore = SSL_set_session(ssl_, copy);
    SSL_SESSION_free(copy);
}

bool
engine::session_reused() const
{
    return SSL_session_reused(ssl_) == 1;
}

engine_result
engine::perform(engine_op op, void* data, std::size_t len)
{
    // No session exists until the first handshake's deferred init;
    // report I/O attempted before then instead of crashing on a null
    // SSL handle.
    if (!ssl_)
        return {
            engine_want::done,
            std::make_error_code(std::errc::invalid_argument), 0};

    ERR_clear_error();

    int ret = 0;
    switch (op)
    {
    case engine_op::handshake_client:
        ret = SSL_connect(ssl_);
        // Over TLS 1.3, a client should offer each session only once. A
        // resumed connection keeps the one it offered until the server sends
        // another, so mark it as not resumable.
        if (ret == 1 && session_reused() && SSL_version(ssl_) == TLS1_3_VERSION)
            std::ignore =
                SSL_CTX_remove_session(nc_->ctx_, SSL_get0_session(ssl_));
        break;
    case engine_op::handshake_server:
        ret = SSL_accept(ssl_);
        break;
    case engine_op::read:
        ret = SSL_read(ssl_, data, static_cast<int>(len));
        break;
    case engine_op::write:
        ret = SSL_write(ssl_, data, static_cast<int>(len));
        break;
    case engine_op::shutdown:
        ret = SSL_shutdown(ssl_);
        break;
    }

    bool const transfer = op == engine_op::read || op == engine_op::write;

    // SSL_shutdown returning 0 means our close_notify was queued but
    // the peer's has not arrived yet: flush it, then read for it.
    if (op == engine_op::shutdown && ret == 0)
        return {
            pending_output() > 0 ? engine_want::output_then_retry
                                 : engine_want::input,
            {},
            0};

    if (transfer ? ret > 0 : ret == 1)
        return {
            pending_output() > 0 ? engine_want::output_then_done
                                 : engine_want::done,
            {},
            transfer ? static_cast<std::size_t>(ret) : 0};

    int const err = SSL_get_error(ssl_, ret);

    if (err == SSL_ERROR_WANT_WRITE)
        return {engine_want::output_then_retry, {}, 0};

    if (err == SSL_ERROR_WANT_READ)
        return {
            pending_output() > 0 ? engine_want::output_then_retry
                                 : engine_want::input,
            {},
            0};

    if (transfer && err == SSL_ERROR_ZERO_RETURN)
    {
        // ZERO_RETURN means the peer's close_notify WAS received (an
        // announced close), unlike the terminal branch's empty-queue
        // fallback below, which means an unannounced one; report eof,
        // not stream_truncated. A received close_notify queues no
        // output, so a plain done skips the flush.
        return {engine_want::done, make_error_code(capy::error::eof), 0};
    }

    std::error_code ec;
    if (op == engine_op::shutdown)
    {
        unsigned long ssl_err = ERR_get_error();
        if (ssl_err == 0 && err == SSL_ERROR_SYSCALL)
        {
            // The socket closed without an OpenSSL-level error, but
            // that can mean either the peer's close_notify already
            // arrived (this operation's fill, or a concurrent reader,
            // consumed it) or the peer vanished mid-shutdown without
            // ever sending one; only RECEIVED_SHUTDOWN tells them
            // apart, and the documented contract promises
            // stream_truncated for the latter, matching the read path
            // and the driver's `map_fill_error` policy.
            // The driver's map_fill_error reports the truncation
            // before a BIO-pair engine can see SYSCALL.
            ec =
                received_shutdown() // LCOV_EXCL_LINE driver maps truncation first
                ? std::error_code{}
                // LCOV_EXCL_LINE driver maps truncation first
                : make_error_code(
                      capy::error::
                          stream_truncated); // LCOV_EXCL_LINE driver maps truncation first
        }
        else
        {
            ec = ssl_err ? make_openssl_error(ssl_err)
                         : make_error_code(capy::error::stream_truncated);
        }
    }
    else
    {
        // SYSCALL and every other terminal code map the same way;
        // map_openssl_fatal() covers both.
        ec = map_openssl_fatal();
    }
    return {
        pending_output() > 0 ? engine_want::output_then_done
                             : engine_want::done,
        ec, 0};
}

std::size_t
engine::put_input(unsigned char const* data, std::size_t len)
{
    int put = BIO_write(ext_bio_, data, static_cast<int>(len));
    return put > 0 ? static_cast<std::size_t>(put) : 0;
}

std::pair<unsigned char*, std::size_t>
engine::input_area()
{
    // A BIO pair hands out a pointer into its own buffer, so the
    // transport reads ciphertext directly into the pair with no staging
    // copy. The buffer is circular: this is only the contiguous run to
    // the wrap, which the driver's read loop already tolerates.
    char* p       = nullptr;
    int const cap = BIO_nwrite0(ext_bio_, &p);
    if (cap <= 0 || !p)
        return {nullptr, 0};
    return {reinterpret_cast<unsigned char*>(p), static_cast<std::size_t>(cap)};
}

void
engine::input_committed(std::size_t n)
{
    if (n == 0)
        return;
    // The bytes were written straight into the region BIO_nwrite0
    // returned; advance the pair's write cursor to make them readable.
    char* p = nullptr;
    BIO_nwrite(ext_bio_, &p, static_cast<int>(n));
}

std::size_t
engine::pending_output() const
{
    return BIO_ctrl_pending(ext_bio_);
}

std::size_t
engine::get_output(unsigned char* data, std::size_t len)
{
    int r = BIO_read(ext_bio_, data, static_cast<int>(len));
    return r > 0 ? static_cast<std::size_t>(r) : 0;
}

bool
engine::received_shutdown() const
{
    return (SSL_get_shutdown(ssl_) & SSL_RECEIVED_SHUTDOWN) != 0;
}

} // namespace openssl

} // namespace detail

} // namespace boost::corosio
