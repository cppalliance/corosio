//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TLS_CONTEXT_HPP
#define BOOST_COROSIO_TLS_CONTEXT_HPP

#include <boost/corosio/detail/config.hpp>

#include <cstddef>
#include <functional>
#include <span>
#include <system_error>
#include <memory>
#include <string_view>

namespace boost::corosio {

//
// Enumerations
//

/** TLS protocol version.

    Specifies the minimum or maximum TLS protocol version to use
    for connections. Only modern, secure versions are supported.

    @see @ref tls_context::set_min_protocol_version
    @see @ref tls_context::set_max_protocol_version
*/
enum class tls_version
{
    /// TLS 1.2 (RFC 5246).
    tls_1_2,

    /// TLS 1.3 (RFC 8446).
    tls_1_3
};

/** Certificate and key file format.

    Specifies the encoding format for certificate and key data.

    @see @ref tls_context::use_certificate
    @see @ref tls_context::use_private_key
*/
enum class tls_file_format
{
    /// PEM format (Base64-encoded with header/footer lines).
    pem,

    /// DER format (raw ASN.1 binary encoding).
    der
};

/** Peer certificate verification mode.

    Controls how the TLS implementation verifies the peer's
    certificate during the handshake.

    @see @ref tls_context::set_verify_mode
*/
enum class tls_verify_mode
{
    /** Do not request or verify the peer certificate.

        This is the default. A client in this mode accepts any server
        certificate. A name given to `set_hostname` is not checked
        either, and a verify callback's verdict is ignored. Set `peer`
        or `require_peer` to authenticate the server.
    */
    none,

    /// Request and verify the peer certificate if presented.
    peer,

    /// Require and verify the peer certificate (fail if not presented).
    require_peer
};

/** Certificate revocation checking policy.

    Controls how certificate revocation status is checked during
    verification.

    @see @ref tls_context::set_revocation_policy
*/
enum class tls_revocation_policy
{
    /// Do not check revocation status.
    disabled,

    /// Check revocation but allow connection if status is unknown.
    soft_fail,

    /// Require successful revocation check (fail if status is unknown).
    hard_fail
};

/** Purpose for password callback invocation.

    Indicates whether the password is needed for reading (decrypting)
    or writing (encrypting) key material.

    @see @ref tls_context::set_password_callback
*/
enum class tls_password_purpose
{
    /// Password needed to decrypt/read protected key material.
    for_reading,

    /// Password needed to encrypt/write protected key material.
    for_writing
};

class tls_context;

/** Exposes the certificate and error state to a verification callback.

    An instance is passed to the callback installed via
    tls_context::set_verify_callback during the TLS handshake. It
    exposes the backend's native verification handle so the callback
    can inspect the certificate and chain currently being verified.

    The value returned by native_handle() is, for the OpenSSL and
    WolfSSL backends, an `X509_STORE_CTX*`. For portable inspection that
    works across backends (for example certificate pinning), prefer
    certificate(), which returns the DER encoding of the certificate
    currently being verified.

    @par Lifetime

    The wrapped handle and the certificate() bytes are owned by the TLS
    backend and are valid only for the duration of a single callback
    invocation. Do not retain them beyond the call.

    @see @ref tls_context::set_verify_callback
*/
class verify_context
{
    void* handle_;
    unsigned char const* der_;
    std::size_t der_len_;
    int depth_;

public:
    /** Construct from a native handle and the current certificate.

        @param handle The backend verification handle (for OpenSSL and
            WolfSSL, an `X509_STORE_CTX*`).
        @param der Pointer to the DER encoding of the certificate under
            verification, or `nullptr` if unavailable.
        @param der_len Length of the DER encoding in bytes.
        @param depth Position of the certificate in the chain; see
            @ref depth.
    */
    verify_context(
        void* handle,
        unsigned char const* der,
        std::size_t der_len,
        int depth = 0) noexcept
        : handle_(handle)
        , der_(der)
        , der_len_(der_len)
        , depth_(depth)
    {
    }

    /** Return the position of the certificate in the peer's chain.

        The callback runs once for each certificate, from the trust
        anchor down to the peer's own certificate. A check meant for the
        peer's certificate alone, such as pinning it, applies only at
        depth 0. It must accept the other certificates, which it has no
        opinion on.

        @return 0 for the peer's own certificate, increasing toward the
            trust anchor.
    */
    int depth() const noexcept
    {
        return depth_;
    }

    /** Return the native verification handle.

        Cast the result to the backend's verification context type
        (e.g. `X509_STORE_CTX*`) to inspect the certificate chain using
        backend-specific APIs.

        @return The native handle, or `nullptr` if none is available.
    */
    void* native_handle() const noexcept
    {
        return handle_;
    }

    /** Return the DER encoding of the certificate being verified.

        This is the portable way to inspect the peer certificate from a
        verification callback. It works identically on every backend,
        without depending on backend-specific build options. A DER
        certificate is an ASN.1 `SEQUENCE`, so the first byte is `0x30`.

        @return A view of the certificate's DER bytes, valid only for the
            duration of the callback. Empty if the certificate is not
            available.
    */
    std::span<unsigned char const> certificate() const noexcept
    {
        return {der_, der_len_};
    }
};

namespace detail {
struct tls_context_data;
tls_context_data const& get_tls_context_data(tls_context const&) noexcept;
bool is_empty_tls_context(tls_context const&) noexcept;
} // namespace detail

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251) // shared_ptr needs dll-interface
#endif

/** Configures the certificates, keys, and protocol settings a TLS stream uses.

    The `tls_context` class provides a backend-agnostic interface for
    configuring TLS connections. It stores credentials (certificates and
    private keys), trust anchors, protocol settings, and verification
    options that are used when establishing TLS connections.

    This class is a shared handle to an opaque implementation. Copies
    share the same underlying state. This allows contexts to be passed
    by value and shared across multiple TLS streams.

    This class abstracts the configuration phase of TLS across the
    OpenSSL and WolfSSL backends. Portable code therefore works
    regardless of which TLS library is linked.

    TLS 1.2 renegotiation follows the TLS library's defaults. A client
    honors a server's request for it. A server refuses a client's
    request on OpenSSL 3 and later but accepts it on OpenSSL 1.1.1.

    @par Modification After Stream Creation

    Modifying a context after creating a TLS stream from it
    results in undefined behavior. Most settings are captured at the
    first handshake of any stream using it; others, such as callbacks,
    are read later. A modification may therefore apply partly or not at
    all.

    If different configurations are needed, create separate context
    objects.

    @par Thread Safety

    Distinct objects: Safe.

    Shared objects: Unsafe. A context must not be modified while
    any thread is creating streams from it.

    @par Example
    @par !example tls_context

    @see @ref tls_role
*/
class BOOST_COROSIO_DECL tls_context
{
    struct implementation;
    std::shared_ptr<implementation> impl_;

    friend detail::tls_context_data const&
    detail::get_tls_context_data(tls_context const&) noexcept;
    friend bool detail::is_empty_tls_context(tls_context const&) noexcept;

    // A moved-from context is empty; configuring it starts over.
    implementation& mutable_impl();

public:
    /** Construct a default TLS context.

        Creates a context with default settings suitable for TLS 1.2
        and TLS 1.3 connections. No certificates or trust anchors are
        loaded; call the appropriate methods to configure credentials
        and verification. The verify mode starts as
        @ref tls_verify_mode::none, which authenticates no peer: a
        client must set a trust anchor and `tls_verify_mode::peer` to
        check the server.

        @par Example
        @par !example tls_context
    */
    tls_context();

    /** Creates a new handle that shares ownership of the underlying
        TLS context state with `other`.

        @param other The context to copy from.
    */
    tls_context(tls_context const& other) = default;

    /** Releases the current context's shared ownership and acquires
        shared ownership of `other`'s underlying state.

        @param other The context to copy from.

        @return Reference to this context.
    */
    tls_context& operator=(tls_context const& other) = default;

    /** Transfers ownership of the TLS context from another instance.

        After the move, `other` is empty. Configuring it again starts
        from the defaults of a newly constructed context; a stream
        made from it while empty fails its handshake with
        `errc::invalid_argument`.

        @param other The context to move from.
    */
    tls_context(tls_context&& other) noexcept = default;

    /** Releases the current context's shared ownership and transfers
        ownership from another instance. After the move, `other` is
        empty, as for the move constructor.

        @param other The context to move from.

        @return Reference to this context.
    */
    tls_context& operator=(tls_context&& other) noexcept = default;

    /** Releases this handle's shared ownership of the underlying
        context. The context state is destroyed when the last handle
        is released.
    */
    ~tls_context() = default;

    //
    // Credential Loading
    //

    /** Load the entity certificate from a memory buffer.

        Sets the certificate that identifies this endpoint to the peer.
        For servers, this is the server certificate. For clients using
        mutual TLS, this is the client certificate.

        The certificate must match the private key loaded via
        `use_private_key()` or `use_private_key_file()`.

        @param certificate The certificate data.

        @param format The encoding format of the certificate data.

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The certificate is recorded and decoded when the
            native context is first built; a malformed certificate surfaces
            as a handshake failure.

        @see @ref use_certificate_file
        @see @ref use_private_key
    */
    [[nodiscard]] std::error_code
    use_certificate(std::string_view certificate, tls_file_format format);

    /** Load the entity certificate from a file.

        Sets the certificate that identifies this endpoint to the peer.
        For servers, this is the server certificate. For clients using
        mutual TLS, this is the client certificate.

        @param filename Path to the certificate file.

        @param format The encoding format of the file.

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            certificate is decoded when the native context is first built;
            a malformed certificate surfaces as a handshake failure.

        @par Example
        @par !example use_certificate_file

        @see @ref use_certificate
        @see @ref use_private_key_file
    */
    [[nodiscard]] std::error_code
    use_certificate_file(std::string_view filename, tls_file_format format);

    /** Load a certificate chain from a memory buffer.

        Loads the entity certificate followed by intermediate CA certificates.
        The chain should be ordered from leaf to root (excluding the root).
        This is the typical format for PEM certificate bundles.

        @param chain The certificate chain data in PEM format (concatenated
            certificates).

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The chain is recorded and decoded when the native
            context is first built; a malformed chain surfaces as a
            handshake failure.

        @see @ref use_certificate_chain_file
    */
    [[nodiscard]] std::error_code use_certificate_chain(std::string_view chain);

    /** Load a certificate chain from a file.

        Loads the entity certificate followed by intermediate CA certificates
        from a PEM file. The file should contain concatenated PEM certificates
        ordered from leaf to root (excluding the root).

        @param filename Path to the certificate chain file.

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            chain is decoded when the native context is first built; a
            malformed chain surfaces as a handshake failure.

        @par Example
        @par !example use_certificate_chain_file

        @see @ref use_certificate_chain
    */
    [[nodiscard]] std::error_code
    use_certificate_chain_file(std::string_view filename);

    /** Load the private key from a memory buffer.

        Sets the private key corresponding to the entity certificate.
        The key must match the certificate loaded via `use_certificate()`
        or `use_certificate_chain()`.

        If the key is encrypted, set a password callback via
        `set_password_callback()` before calling this function.

        @param private_key The private key data.

        @param format The encoding format of the key data.

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The key is recorded and decoded when the native
        context is first built. Three faults surface only as a handshake
        failure: a malformed key, a missing password callback for an
        encrypted key, and a certificate mismatch.

        @see @ref use_private_key_file
        @see @ref set_password_callback
    */
    [[nodiscard]] std::error_code
    use_private_key(std::string_view private_key, tls_file_format format);

    /** Load the private key from a file.

        Sets the private key corresponding to the entity certificate.
        The key must match the certificate loaded via `use_certificate_file()`
        or `use_certificate_chain_file()`.

        If the key file is encrypted, set a password callback via
        `set_password_callback()` before calling this function.

        @param filename Path to the private key file.

        @param format The encoding format of the file.

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            key is decoded when the native context is first built; a
            malformed key or a certificate mismatch surfaces as a
            handshake failure.

        @par Example
        @par !example use_private_key_file

        @see @ref use_private_key
        @see @ref set_password_callback
    */
    [[nodiscard]] std::error_code
    use_private_key_file(std::string_view filename, tls_file_format format);

    /** Load credentials from a PKCS#12 bundle in memory.

        PKCS#12 (also known as PFX) is a binary format that bundles a
        certificate, private key, and optionally intermediate certificates
        into a single password-protected file.

        @param data The PKCS#12 bundle data.

        @param passphrase The password protecting the bundle.

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The bundle is recorded and decoded into the
        certificate, private key, and chain when the native context is
        first built. A malformed bundle or a wrong passphrase surfaces as a
        handshake failure.

        @note Intermediate certificates inside the bundle are loaded and
            sent during the handshake on both backends.

        @see @ref use_pkcs12_file
    */
    [[nodiscard]] std::error_code
    use_pkcs12(std::string_view data, std::string_view passphrase);

    /** Load credentials from a PKCS#12 file.

        PKCS#12 (also known as PFX) is a binary format that bundles a
        certificate, private key, and optionally intermediate certificates
        into a single password-protected file. This is common on Windows
        and for certificates exported from browsers.

        @param filename Path to the PKCS#12 file.

        @param passphrase The password protecting the file.

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            bundle is decoded when the native context is first built; a
            malformed bundle or wrong passphrase surfaces as a handshake
            failure.

        @note Intermediate certificates inside the bundle are loaded and
            sent during the handshake on both backends.

        @par Example
        @par !example use_pkcs12_file

        @see @ref use_pkcs12
    */
    [[nodiscard]] std::error_code
    use_pkcs12_file(std::string_view filename, std::string_view passphrase);

    //
    // Trust Anchors
    //

    /** Add a certificate authority for peer verification.

        Adds one or more CA certificates to the trust store used for
        verifying peer certificates. The data may contain multiple
        concatenated PEM certificates.

        @param ca The CA certificate data in PEM format.

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The certificates are recorded and decoded when
            the native context is first built. Whether a malformed
            certificate fails the handshake depends on the backend. On
            OpenSSL, any one does. WolfSSL skips certificates it cannot
            use and fails only when none load.

        @see @ref load_verify_file
        @see @ref set_default_verify_paths
    */
    [[nodiscard]] std::error_code
    add_certificate_authority(std::string_view ca);

    /** Load CA certificates from a file.

        Loads one or more CA certificates from a PEM file. The file may
        contain multiple concatenated PEM certificates.

        @param filename Path to a PEM file containing CA certificates.

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            certificates are decoded when the native context is first
            built. Malformed certificates are handled as described for
            `add_certificate_authority()`.

        @par Example
        @par !example load_verify_file

        @see @ref add_certificate_authority
        @see @ref add_verify_path
    */
    [[nodiscard]] std::error_code load_verify_file(std::string_view filename);

    /** Add a directory of CA certificates for verification.

        Adds a directory of CA certificates to the trust store. The
        directory is applied when the native context is first built from
        this context.

        The expected directory layout depends on the backend. OpenSSL
        performs on-demand lookups. Each certificate file must be named
        by its subject-name hash, as generated by `openssl rehash` or
        `c_rehash`. WolfSSL loads every certificate file in the
        directory.

        @param path Path to the directory of CA certificates.

        @return Success. The path is recorded and applied when the native
        context is built. A directory that cannot be read at that time is
        skipped rather than reported here.

        @par Example
        @par !example add_verify_path

        @see @ref load_verify_file
        @see @ref set_default_verify_paths
    */
    [[nodiscard]] std::error_code add_verify_path(std::string_view path);

    /** Use the system default CA certificate store.

        Configures the context to use the backend's default trust store
        for peer certificate verification. This is the
        recommended approach for HTTPS clients connecting to public
        servers.

        The system store is loaded when the native context is first built
        from this context. For a verified-safe client, combine this with
        `set_verify_mode( tls_verify_mode::peer )` and, when connecting by
        name, `tls_stream::set_hostname()`.

        @return Success. The request is recorded and applied when the
        native context is built. A system store that cannot be loaded at
        that time is skipped rather than reported here. A context that
        must reject unverified peers should therefore also use
        `set_verify_mode( tls_verify_mode::peer )`.

        @note OpenSSL reads the CA file and directory it was built with,
            or those named by `SSL_CERT_FILE` and `SSL_CERT_DIR`. It does
            not read the macOS Keychain or the Windows Certificate Store.
            WolfSSL reads the platform store and requires a build with
            `WOLFSSL_SYS_CA_CERTS`; without it this call has no effect.

        @par Example
        @par !example set_default_verify_paths

        @see @ref load_verify_file
        @see @ref add_verify_path
        @see @ref set_verify_mode
    */
    [[nodiscard]] std::error_code set_default_verify_paths();

    //
    // Protocol Configuration
    //

    /** Set the minimum TLS protocol version.

        Connections reject protocol versions older than this.
        The default allows TLS 1.2 and newer.

        @param v The minimum protocol version to accept.

        @return Success. The version is recorded and applied when the
            native context is first built.

        @par Example
        @par !example set_min_protocol_version

        @see @ref set_max_protocol_version
    */
    [[nodiscard]] std::error_code set_min_protocol_version(tls_version v);

    /** Set the maximum TLS protocol version.

        Connections do not negotiate protocol versions newer than this.
        The default allows the newest supported version.

        @param v The maximum protocol version to accept.

        @return Success. The version is recorded and applied when the
            native context is first built.

        @note On WolfSSL the ceiling is applied by selecting a
        version-specific method, because no native set-max API exists. An
        invalid window, where the minimum exceeds the maximum, yields a
        context that fails the handshake.

        @see @ref set_min_protocol_version
    */
    [[nodiscard]] std::error_code set_max_protocol_version(tls_version v);

    /** Set the allowed cipher suites.

        Configures which cipher suites may be used for connections.
        The format is backend-specific but typically follows OpenSSL
        cipher list syntax.

        @param ciphers The cipher suite specification string.

        @return Success. The string is recorded and applied when the
            native context is first built; an invalid cipher string
            surfaces as a handshake failure.

        @par Example
        @par !example set_ciphersuites

        @note This configures cipher suites for TLS 1.2 and below. For
            TLS 1.3, use @ref set_ciphersuites_tls13.
    */
    [[nodiscard]] std::error_code set_ciphersuites(std::string_view ciphers);

    /** Set the allowed TLS 1.3 cipher suites.

        TLS 1.3 uses a distinct, fixed set of cipher suites configured
        separately from earlier versions. The format is a colon-separated
        list of TLS 1.3 suite names.

        @param ciphers The TLS 1.3 cipher suite list.

        @return Success. The string is recorded and applied when the
            native context is first built; an invalid cipher string
            surfaces as a handshake failure.

        @par Example
        @par !example set_ciphersuites_tls13

        @note On the WolfSSL backend, TLS 1.2 and TLS 1.3 suites share a
            single cipher list; this call and @ref set_ciphersuites are
            merged into one list.

        @see @ref set_ciphersuites
    */
    [[nodiscard]] std::error_code
    set_ciphersuites_tls13(std::string_view ciphers);

    /** Set the ALPN protocol list.

        Configures Application-Layer Protocol Negotiation (ALPN) for
        the connection. ALPN is used to negotiate which application
        protocol to use over the TLS connection (e.g., "h2" for HTTP/2,
        "http/1.1" for HTTP/1.1).

        The protocols are tried in preference order (first = highest).

        @param protocols Ordered list of protocol identifiers.

        @return Success, or an error if ALPN configuration fails.

        @note Read the negotiated protocol after the handshake via
            @ref tls_stream::alpn_protocol. On WolfSSL, ALPN requires a
            build with `HAVE_ALPN`; without it, offering protocols fails
            the handshake with `std::errc::function_not_supported` rather
            than negotiate nothing silently.

        @par Example
        @par !example set_alpn
    */
    [[nodiscard]] std::error_code
    set_alpn(std::initializer_list<std::string_view> protocols);

    //
    // Certificate Verification
    //

    /** Set the peer certificate verification mode.

        Controls whether and how peer certificates are verified during
        the TLS handshake.

        A handshake that resumes a session does not verify the peer's
        certificate again, on a client or a server. Servers resume sessions
        without any configuration. See @ref tls_stream::set_session.

        @param mode The verification mode to use.

        @return Success. The mode is recorded and applied when the native
            context is first built.

        @par Example
        @par !example set_verify_mode

        @see @ref tls_verify_mode
    */
    [[nodiscard]] std::error_code set_verify_mode(tls_verify_mode mode);

    /** Set the maximum certificate chain verification depth.

        Limits how many intermediate certificates can appear between
        the peer certificate and a trusted root. The default is
        typically 100, which is sufficient for most certificate chains.

        @param depth Maximum number of intermediate certificates allowed.

        @return Success. The depth is recorded and applied when the native
            context is first built.

        @par Example
        @par !example set_verify_depth
    */
    [[nodiscard]] std::error_code set_verify_depth(int depth);

    /** Set a custom certificate verification callback.

        Installs a callback that is invoked during certificate chain
        verification. The callback can perform additional validation
        beyond the standard checks and can override verification
        results.

        The callback receives the built-in verification result so far and
        a `verify_context` describing the certificate being verified. Return
        `true` to accept the certificate, `false` to reject. The verdict
        counts only when the verify mode is `peer` or `require_peer`;
        under @ref tls_verify_mode::none the library ignores it. Inspect
        the certificate portably via `verify_context::certificate()` (its
        DER encoding) — for example to pin a specific certificate.

        The callback does not run in a handshake that resumes a session, on
        a client or a server. The peer sends no certificate then. See
        @ref tls_stream::set_session.

        @par Backend Support

        The exact set of certificates the callback sees differs by backend:

        - OpenSSL: the callback runs once per certificate in the chain,
          including certificates that passed the built-in checks. It can
          therefore relax verification by returning `true` for a
          certificate the library rejected. It can also tighten
          verification by returning `false` for a certificate the library
          accepted, as pinning does.
        - WolfSSL built with `WOLFSSL_ALWAYS_VERIFY_CB` (implied by
          `--enable-opensslextra`): same as OpenSSL.
        - WolfSSL without that option: the library invokes the callback
          only on verification *failure*, so it cannot be honored on a
          successful handshake. Silently ignoring a verification-tightening
          callback would fail open. On such a build, a context that carries
          a callback instead **fails the handshake** with
          `std::errc::function_not_supported`. Rebuild
          WolfSSL with `WOLFSSL_ALWAYS_VERIFY_CB`, or omit the callback.

        @note The callback must not throw. It is called from inside the
            TLS library, which cannot unwind an exception.

        @tparam Callback A callable with signature
            `bool( bool preverified, verify_context& ctx )`.

        @param callback The verification callback. Recorded here and
            applied during the handshake; on a WolfSSL build that
            cannot honor it, the handshake fails with
            `std::errc::function_not_supported` (see Backend Support).

        @par Example
        @par !example set_verify_callback

        @see @ref verify_context
        @see @ref set_verify_mode
    */
    template<typename Callback>
    void set_verify_callback(Callback callback);

    /** Set a callback for Server Name Indication (SNI).

        For server connections, this callback is invoked during the TLS
        handshake when a client sends an SNI extension. The callback
        receives the requested hostname and can accept or reject the
        connection.

        @note The callback must not throw. It is called from inside the
            TLS library, which cannot unwind an exception.

        @tparam Callback A callable with signature
            `bool( std::string_view hostname )`.

        @param callback The SNI callback. Return `true` to accept the
            connection or `false` to reject it with an alert.

        @par Example
        @par !example set_servername_callback

        @note For virtual hosting with different certificates per hostname,
            create separate contexts and select the appropriate one before
            creating the TLS stream.

        @see @ref tls_stream::set_hostname
    */
    template<typename Callback>
    void set_servername_callback(Callback callback);

private:
    void set_servername_callback_impl(
        std::function<bool(std::string_view)> callback);

    void set_password_callback_impl(
        std::function<std::string(std::size_t, tls_password_purpose)> callback);

    void set_verify_callback_impl(
        std::function<bool(bool, verify_context&)> callback);

public:
    //
    // Revocation Checking
    //

    /** Add a Certificate Revocation List from memory.

        Adds a CRL to the verification store for checking whether
        certificates are revoked. CRLs are typically fetched
        from the URLs in a certificate's CRL Distribution Points
        extension.

        @param crl The CRL data in DER or PEM format. PEM data may hold
            several CRLs; all of them are loaded. On WolfSSL a CRL loads
            only if its issuer is already a trust anchor; one signed by
            an intermediate CA fails the handshake. WolfSSL also holds
            one CRL per issuer. One with a higher CRL number replaces
            the held one, and any other from that issuer fails the
            handshake. An issuer that splits its revocations across
            several current CRLs is therefore not supported there.

        @return Success, or `std::errc::value_too_large` for input of
            2 GiB or more. The CRL is recorded and decoded when the native
            context is first built; a malformed CRL surfaces as a
            handshake failure.

        @note CRLs are consulted only when a revocation policy is set via
            @ref set_revocation_policy. On WolfSSL, CRL checking requires
            version 5.7.4 or later, built with `HAVE_CRL`; without it, a
            revocation policy other than `disabled` fails the handshake with
            `std::errc::function_not_supported`.

        @see @ref add_crl_file
        @see @ref set_revocation_policy
    */
    [[nodiscard]] std::error_code add_crl(std::string_view crl);

    /** Add a Certificate Revocation List from a file.

        Adds a CRL to the verification store for checking whether
        certificates are revoked.

        @param filename Path to a CRL file (DER or PEM format).

        @return Success, or an error if the file could not be read or holds
            2 GiB or more. The
            CRL is decoded when the native context is first built; a
            malformed CRL surfaces as a handshake failure.

        @note CRLs are consulted only when a revocation policy is set via
            @ref set_revocation_policy (WolfSSL requires version
            5.7.4 or later, built with `HAVE_CRL`).

        @par Example
        @par !example add_crl_file

        @see @ref add_crl
        @see @ref set_revocation_policy
    */
    [[nodiscard]] std::error_code add_crl_file(std::string_view filename);

    /** Set the certificate revocation checking policy.

        Controls how certificate revocation status is checked during
        verification via CRLs.

        @param policy The revocation checking policy.

        @par Example
        @par !example set_revocation_policy

        @note Revocation is checked via CRLs supplied with @ref add_crl /
            @ref add_crl_file. Every certificate in the chain is checked,
            so a revoked intermediate CA rejects the certificates it
            issued; a self-signed trust anchor needs no CRL. `soft_fail`
            accepts a certificate whose status cannot be determined
            (missing/expired CRL) but rejects one that is actually
            revoked. `hard_fail` also rejects unknown status, which
            requires a CRL from the issuer of each certificate in the
            chain. On WolfSSL `soft_fail` accepts only a missing CRL: an
            expired one rejects, because WolfSSL does not look the
            certificate up in it. The policy does not apply to OCSP
            stapling, which @ref set_require_ocsp_staple controls. On
            WolfSSL a non-disabled policy requires version 5.7.4 or
            later, built with `HAVE_CRL`, else the handshake fails with
            `std::errc::function_not_supported`.

        @see @ref tls_revocation_policy
        @see @ref add_crl
    */
    void set_revocation_policy(tls_revocation_policy policy);

    /** Set the OCSP response a server staples to its certificate.

        OCSP stapling lets a server send a client its certificate's
        revocation status during the handshake. The status is an OCSP
        response, signed by the certificate's issuer or by a responder
        the issuer authorized. The client checks the response without
        contacting the responder.

        The server staples the response only for a client that asks
        for one. It sends the response unchanged and does not check
        it. A response expires at its `nextUpdate` time, after which
        a client that checks it rejects the handshake. Fetch a fresh
        response before then, and serve it from a newly constructed
        context.

        @warning Do not set the fresh response on a copy of a context that
            is in use. Copies share their state, so this modifies the
            original too, while its handshakes may be reading the old
            response. That is undefined behavior.

        @param response The DER-encoded OCSP response for the entity
            certificate. An empty response turns stapling off.

        @return Success, or `std::errc::value_too_large` for a response
            of more than 16380 bytes, the most an OpenSSL client accepts
            over TLS 1.2. RFC 6066 allows more, but a server cannot know
            which library its clients use.

        @note On OpenSSL, stapling requires that
            `openssl_supports_ocsp( tls_role::server )` returns `true`,
            as it does unless OpenSSL was built with `no-ocsp` or is
            version 3.6.0. Otherwise every server handshake from a
            context with a response fails with
            `std::errc::function_not_supported`, even for a client that
            does not ask for a staple.

        @note OpenSSL 3.6 and later staples nothing if it cannot parse the
            response. From 3.6.1 on, it must also know the hash that
            identifies the certificate in the response. If it does not,
            the handshake fails for a client that asks for a staple.
            CAs use SHA-1 or SHA-256, which it knows.

        @note On WolfSSL, stapling requires a build for which
            `wolfssl_supports_ocsp( tls_role::server )` returns `true`.
            On another build, a server handshake from a context with a
            response fails with `std::errc::function_not_supported`.

        @par Example
        @par !example set_ocsp_staple

        @see @ref set_require_ocsp_staple
    */
    [[nodiscard]] std::error_code set_ocsp_staple(std::string_view response);

    /** Require the server to staple a valid OCSP response.

        A client that requires a staple asks the server for one during
        the handshake. The handshake then fails unless the server
        staples a response that meets all of these conditions:

        - The certificate's issuer signed it, or a responder that the
          issuer certified for OCSP signing did.
        - The signer chains to a trust anchor of this context.
        - It gives the status of the server's own certificate as good.
        - It has a `nextUpdate` time, and the current time lies between
          its `thisUpdate` and `nextUpdate` times. OpenSSL allows five
          minutes of clock skew, and WolfSSL none by default.

        A revoked or unknown status therefore fails the handshake. So
        do a missing response and a response that does not verify.
        Only the server's own certificate needs a staple. Check the
        intermediate certificates with CRLs, through
        @ref set_revocation_policy. The policy applies to the
        certificates as usual, but not to the staple's signer: a
        responder that a loaded CRL revokes can still sign one.

        A handshake that resumes a session needs no staple. See
        @ref tls_stream::set_session.

        @param require `true` to require a valid staple. The default,
            `false`, neither asks for nor checks a staple.

        @note Set the trust anchors of this context before you require a
            staple, because the staple is checked against them. Set
            @ref tls_verify_mode::peer as well. The staple vouches for a
            certificate, and only peer verification authenticates the
            server that presents it.

        @par OpenSSL
        The client needs a build for which
        `openssl_supports_ocsp( tls_role::client )` returns `true`, as it
        does unless OpenSSL was built with `no-ocsp`. On another build,
        the handshake fails with `std::errc::function_not_supported`.

        The security level applies to the staple as it does to
        certificates. It covers the response's signature, the signer's
        key, and the certificate of a responder. OpenSSL 3 rejects MD5
        and SHA-1 signatures at its default level. The hash that
        identifies the certificate in the response is not a signature,
        and may be SHA-1.

        @par WolfSSL
        The handshake fails with `std::errc::function_not_supported` in
        each of these cases. In the last three, WolfSSL would lose a
        check.

        - `wolfssl_supports_ocsp( tls_role::client )` returns `false`.
        - The maximum protocol version is below TLS 1.3. The client
          offers only TLS 1.3, so the handshake also fails with a server
          that is limited to TLS 1.2.
        - The revocation policy is not `disabled`. WolfSSL skips the CRL
          check of a certificate whose status it asked to be stapled.
        - The context uses @ref set_default_verify_paths, and WolfSSL
          leaves the system trust store to Apple's own validation, as it
          does on iOS. WolfSSL then lacks the trust anchors to check the
          staple against.

        WolfSSL also differs from OpenSSL in these ways:

        - A verify callback can only reject certificates. If it returns
          `true` for a certificate that failed verification, the
          handshake still fails. WolfSSL would otherwise let a CA that
          only the callback accepted sign the staple. On OpenSSL, the
          callback can accept such a certificate, and the staple is
          still checked.
        - Under @ref tls_verify_mode::none, the default, WolfSSL rejects a
          good staple if an intermediate CA that is not a trust anchor
          issued the server's certificate. Set `tls_verify_mode::peer` to
          avoid this.
        - Over TLS 1.3, a server may also staple responses for its
          intermediate certificates. WolfSSL checks them too, and rejects
          the handshake if one is not valid. OpenSSL ignores them.
        - If a response holds several statuses for the server's
          certificate, WolfSSL reads only the first. OpenSSL requires
          each to be good.
        - WolfSSL rejects a good response that identifies the certificate
          with SHA-256 hashes. It accepts only SHA-1 ones, which the
          `openssl ocsp` command asks for by default. A WolfSSL built
          without SHA-1 accepts only SHA-256 ones.
        - WolfSSL accepts a response without a `nextUpdate` time.
        - WolfSSL can reject a good staple if several trust anchors have
          the same subject name, as when a CA replaces its key. If the
          response identifies its signer by that name, WolfSSL tries only
          one of the anchors. To avoid this, trust only the anchor in
          use, or have the CA identify the signer by the hash of its key.

        @par Example
        @par !example set_require_ocsp_staple

        @see @ref set_ocsp_staple
        @see @ref set_revocation_policy
    */
    void set_require_ocsp_staple(bool require);

    //
    // Password Handling
    //

    /** Set the password callback for encrypted keys.

        Installs a callback that provides passwords for encrypted
        private keys and PKCS#12 files. The callback is invoked when
        loading encrypted key material.

        @note The callback must not throw. It is called from inside the
            TLS library, which cannot unwind an exception.

        @tparam Callback A callable with signature
            `std::string( std::size_t max_length, tls_password_purpose purpose )`.

        @param callback The password callback. It receives the maximum
            password length and the purpose (reading or writing), and
            returns the password string.

        @par Example
        @par !example set_password_callback

        @see @ref tls_password_purpose
    */
    template<typename Callback>
    void set_password_callback(Callback callback);
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

template<typename Callback>
void
tls_context::set_servername_callback(Callback callback)
{
    set_servername_callback_impl(std::move(callback));
}

template<typename Callback>
void
tls_context::set_password_callback(Callback callback)
{
    set_password_callback_impl(std::move(callback));
}

template<typename Callback>
void
tls_context::set_verify_callback(Callback callback)
{
    set_verify_callback_impl(std::move(callback));
}

} // namespace boost::corosio

#endif
