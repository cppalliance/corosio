//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef SRC_TLS_DETAIL_CONTEXT_IMPL_HPP
#define SRC_TLS_DETAIL_CONTEXT_IMPL_HPP

#include <boost/corosio/tls_context.hpp>

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace boost::corosio {

namespace detail {

/** Abstract base for cached native SSL contexts.

    Stored in context::implementation as an intrusive linked list.
    Each TLS backend derives from this to cache its native
    context handle ( WOLFSSL_CTX*, SSL_CTX*, etc. ).
*/
class native_context_base
{
public:
    native_context_base* next_ = nullptr;
    void const* service_       = nullptr;

    virtual ~native_context_base() = default;
};

/// Overwrite secret bytes.
inline void
secure_erase(void* data, std::size_t n) noexcept
{
    // Volatile stores, so writes to memory about to be freed are not
    // optimized away.
    auto* p = static_cast<volatile unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i)
        p[i] = 0;
}

/// Overwrite a secret string's bytes, then empty it.
inline void
secure_erase(std::string& s) noexcept
{
    secure_erase(s.data(), s.size());
    s.clear();
}

struct tls_context_data
{
    // Credentials

    std::string entity_certificate;
    tls_file_format entity_cert_format = tls_file_format::pem;
    std::string certificate_chain;
    std::string private_key;
    tls_file_format private_key_format = tls_file_format::pem;

    // PKCS#12 bundle (decoded by the backend into cert/key/chain).
    std::string pkcs12_data;
    std::string pkcs12_password;

    // Trust anchors

    std::vector<std::string> ca_certificates;
    std::vector<std::string> verify_paths;
    bool use_default_verify_paths = false;

    // Protocol settings

    tls_version min_version = tls_version::tls_1_2;
    tls_version max_version = tls_version::tls_1_3;
    std::string ciphersuites;       // TLS 1.2 and below (cipher list)
    std::string ciphersuites_tls13; // TLS 1.3 ciphersuites
    std::vector<std::string> alpn_protocols;

    // Verification

    tls_verify_mode verification_mode = tls_verify_mode::none;
    int verify_depth                  = 100;
    std::function<bool(bool, verify_context&)> verify_callback;

    // SNI (Server Name Indication)

    std::function<bool(std::string_view)> servername_callback;

    // Revocation

    std::vector<std::string> crls;
    tls_revocation_policy revocation = tls_revocation_policy::disabled;

    // OCSP stapling

    std::string ocsp_staple; // DER response a server staples; empty for none
    bool require_ocsp_staple = false;

    // Password

    std::function<std::string(std::size_t, tls_password_purpose)>
        password_callback;

    // Cached native contexts (intrusive list)

    mutable std::mutex native_contexts_mutex_;
    mutable native_context_base* native_contexts_ = nullptr;

    /** Find or insert a cached native context.

        @param service The unique key for the backend.
        @param create Factory function called if not found.

        @return Pointer to the cached native context.
    */
    template<typename Factory>
    native_context_base* find(void const* service, Factory&& create) const
    {
        std::lock_guard<std::mutex> lock(native_contexts_mutex_);

        for (auto* p = native_contexts_; p; p = p->next_)
            if (p->service_ == service)
                return p;

        // Not found - create and prepend
        auto* ctx        = create();
        ctx->service_    = service;
        ctx->next_       = native_contexts_;
        native_contexts_ = ctx;
        return ctx;
    }

    ~tls_context_data()
    {
        // Clean up cached native contexts (no lock needed - destructor)
        while (native_contexts_)
        {
            auto* next = native_contexts_->next_;
            delete native_contexts_;
            native_contexts_ = next;
        }
        secure_erase(private_key);
        secure_erase(pkcs12_data);
        secure_erase(pkcs12_password);
    }
};

} // namespace detail

/** Implementation of tls_context.

    Contains all portable TLS configuration data plus
    cached native SSL contexts as an intrusive list.
*/
struct tls_context::implementation : detail::tls_context_data
{};

namespace detail {

/** Return the TLS context data.

    Provides read-only access to the portable configuration
    stored in the context.

    @param ctx The TLS context.

    @pre `!is_empty_tls_context(ctx)`.

    @return Reference to the context implementation.
*/
inline tls_context_data const&
get_tls_context_data(tls_context const& ctx) noexcept
{
    return *ctx.impl_;
}

/// Return true for a moved-from context, which holds no configuration.
inline bool
is_empty_tls_context(tls_context const& ctx) noexcept
{
    return !ctx.impl_;
}

} // namespace detail

} // namespace boost::corosio

#endif
