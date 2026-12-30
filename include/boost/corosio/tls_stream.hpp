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

#ifndef BOOST_COROSIO_TLS_STREAM_HPP
#define BOOST_COROSIO_TLS_STREAM_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/tls_session.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/task.hpp>

#include <cstddef>
#include <string_view>

namespace boost::corosio {

namespace detail {

/** A transport a TLS stream owns, held apart from its `any_stream`.

    Destroying the stream cancels the transport's pending operations
    while the TLS state they complete into stays alive; the transport
    itself outlives every operation that could be parked on it.
*/
struct tls_owned_transport
{
    /// The owned transport, or null in reference mode.
    void* p = nullptr;

    /// Destroy the transport `p` points to.
    void (*destroy)(void*) noexcept = nullptr;

    /// Cancel the transport's pending operations, or null if it can't.
    void (*cancel)(void*) noexcept = nullptr;
};

/// Destroy an owned transport of type `S`.
template<class S>
void
destroy_owned_transport(void* p) noexcept
{
    delete static_cast<S*>(p);
}

/// Cancel an owned transport of type `S`'s pending operations.
template<class S>
void
cancel_owned_transport(void* p) noexcept
{
    static_cast<S*>(p)->cancel();
}

/// Make the owned-transport record for a transport of type `S`.
template<class S>
tls_owned_transport
make_owned_transport(S* p) noexcept
{
    tls_owned_transport t{p, &destroy_owned_transport<S>, nullptr};
    if constexpr (requires(S& s) {
                      { s.cancel() } noexcept;
                  })
        t.cancel = &cancel_owned_transport<S>;
    return t;
}

} // namespace detail

/** TLS handshake role.

    Specifies whether to perform the TLS handshake as a client or server.

    @see @ref tls_stream::handshake
*/
enum class tls_role
{
    /// Perform handshake as the connecting client.
    client,

    /// Perform handshake as the accepting server.
    server
};

/** Reads, writes, and manages the handshake lifecycle of a TLS
    session over an underlying stream.

    This class provides a runtime-polymorphic interface for TLS
    implementations. Derived classes (`openssl_stream`, `wolfssl_stream`)
    implement the virtual functions to provide backend-specific
    TLS functionality.

    An @ref io_stream represents OS-level I/O completed by the kernel.
    TLS streams are coroutine-based instead: their operations are
    coroutines that orchestrate sub-operations on the underlying stream.

    The non-virtual template wrappers (`read_some`, `write_some`)
    satisfy the `capy::Stream` concept, enabling TLS streams to
    be used anywhere a Stream is expected.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe, with one exception: one read operation and
    one write operation may be in flight simultaneously. `shutdown()`
    may overlap a pending read. On a multi-threaded execution context,
    all operations on one stream must run within the same
    `capy::strand`, or must otherwise never run concurrently. A
    single-threaded context needs no strand.

    @see @ref openssl_stream, @ref wolfssl_stream
*/
class BOOST_COROSIO_DECL tls_stream
{
    // Return the buffer one engine call transfers through: the first
    // that holds any bytes, since a TLS engine moves one contiguous
    // range per call.
    template<class Buffer, class Buffers>
    static Buffer
    transfer_buffer(Buffers const& buffers) noexcept
    {
        auto it        = capy::buffer_sequence_begin(buffers);
        auto const end = capy::buffer_sequence_end(buffers);
        for (; it != end; ++it)
        {
            Buffer b(*it);
            if (b.size() != 0)
                return b;
        }
        return {};
    }

public:
    /// Destroy the TLS stream.
    virtual ~tls_stream() = default;

    /// Copy construction is disabled; copying a stream would slice the derived session.
    tls_stream(tls_stream const&) = delete;
    /// Copy assignment is disabled; copying a stream would slice the derived session.
    tls_stream& operator=(tls_stream const&) = delete;

    /** Initiate an asynchronous read operation.

        Reads decrypted data into the provided buffer sequence. The
        operation completes when it reads at least one byte,
        or an error occurs. A sequence with no bytes completes at
        once with no bytes read; the only error it can report is one
        deferred from an earlier operation. After a failed handshake,
        a read reports that handshake's error.

        This non-virtual template wrapper satisfies the `capy::Stream`
        concept by delegating to the virtual `do_read_some`.

        @par Thread Safety
        May run concurrently with one operation in the other
        direction, subject to the class-level threading contract.
        Two concurrent operations in the same direction are
        undefined.

        @param buffers The buffer sequence to read data into.

        @return An awaitable yielding `(error_code,std::size_t)`.
    */
    template<capy::MutableBufferSequence Buffers>
    [[nodiscard]] auto read_some(Buffers const& buffers)
    {
        return do_read_some(
            transfer_buffer<capy::mutable_buffer>(buffers));
    }

    /** Initiate an asynchronous write operation.

        Encrypts and writes data from the provided buffer sequence.
        The operation completes when it writes at least one byte,
        or an error occurs. A sequence with no bytes completes at
        once with no bytes written; the only error it can report is one
        deferred from an earlier operation.

        A write reports an error, sending nothing, once the stream can
        no longer carry data. That happens after a failed handshake (its
        error) and after `shutdown()` was called (`errc::broken_pipe`). Only a new
        handshake clears these states.

        This non-virtual template wrapper satisfies the `capy::Stream`
        concept by delegating to the virtual `do_write_some`.

        @par Thread Safety
        May run concurrently with one operation in the other
        direction, subject to the class-level threading contract.
        Two concurrent operations in the same direction are
        undefined.

        @param buffers The buffer sequence containing data to write.

        @return An awaitable yielding `(error_code,std::size_t)`.
    */
    template<capy::ConstBufferSequence Buffers>
    [[nodiscard]] auto write_some(Buffers const& buffers)
    {
        return do_write_some(
            transfer_buffer<capy::const_buffer>(buffers));
    }

    /** Asynchronously perform the TLS handshake.

        Initiates the TLS handshake process. For client connections,
        this sends the ClientHello and processes the server's response.
        For server connections, this waits for the ClientHello and
        sends the server's response.

        A handshake attempt consumes the stream state, whether it
        succeeds or not. A subsequent call behaves as if `reset()` ran
        first, and performs a fresh handshake using the current
        configuration.

        @pre The underlying stream must be connected. No other TLS
            operation may be in progress on this stream.

        @param role The handshake role, client or server.

        @return An awaitable yielding `(error_code)`.
    */
    [[nodiscard]] virtual capy::task<capy::results<>> handshake(tls_role role) = 0;

    /** Asynchronously perform a graceful TLS shutdown.

        Initiates the TLS shutdown sequence by sending a close_notify
        alert and waiting for the peer's close_notify response.

        @pre A handshake must have completed successfully. May overlap
            a pending read. No concurrent write may be in progress.

        @par Postconditions
        If the transport ends before the peer's close_notify arrives,
        the result is `capy::error::stream_truncated`, not success. An
        unannounced close is indistinguishable from a truncation attack,
        so it must not be reported as a clean shutdown. A shutdown
        stopped mid-flight reports canceled. Any other transport
        error propagates unchanged.

        @return An awaitable yielding `(error_code)`.
    */
    [[nodiscard]] virtual capy::task<capy::results<>> shutdown() = 0;

    /** Cancel operations pending on the owned underlying stream.

        Operations parked on the underlying stream complete with
        `capy::error::canceled`. A stream that owns another TLS stream
        reaches the innermost transport through this, so destroying
        the outer stream cancels a read parked through both.

        In reference mode, and when the owned stream has no `cancel()`
        member, this does nothing; cancel the underlying stream
        directly instead.

        @par Thread Safety
        Not thread safe with respect to destroying or moving this
        stream.
    */
    virtual void cancel() noexcept = 0;

    /** Reset TLS session state for reuse.

        Releases TLS session state including session keys and peer
        certificates, returning the stream to a state where
        `handshake()` can be called again. Internal memory
        allocations (I/O buffers) are preserved.

        Calling `handshake()` on a previously-used stream
        implicitly performs a reset first, so explicit calls
        are only needed to eagerly release session state.

        @pre No TLS operation (handshake, read, write, shutdown) is
            in progress.

        @par Thread Safety
        Not thread safe. The caller must ensure no concurrent
        operations are in progress on this stream.

        @note If called mid-session before `shutdown()`, pending
            TLS data is discarded and the peer observes a
            truncated stream.
    */
    virtual void reset() = 0;

    /** Set the peer hostname for SNI and certificate verification.

        Configures the hostname sent in the TLS Server Name
        Indication extension and matched against the peer
        certificate during verification. Matching happens only when
        the context's verify mode is not `tls_verify_mode::none`.
        The value takes effect at the next `handshake()`; an
        established session is not affected. It persists across `reset()`, so a stream reused
        to reach a different host must set the new name before
        handshaking again.

        An empty hostname (the default) disables SNI and hostname
        verification.

        DNS names are matched by the TLS library's own rules. Those
        accept a wildcard covering part of a label (`w*.example.com`).
        Some library versions also fall back to the subject common name
        of a certificate that lists no DNS names.

        If `hostname` is an IP literal (IPv4 or IPv6), it is matched
        against the certificate's iPAddress entries instead of its DNS
        names. No SNI is sent, because RFC 6066 excludes literals.
        A backend build that cannot match iPAddress entries fails the
        handshake with `std::errc::function_not_supported` rather
        than skip verification.

        @par Postconditions
        The next `handshake()` uses `hostname` for SNI and
        certificate verification, or neither if it is empty.

        @note The hostname is used for client handshakes only;
        it is ignored when handshaking as a server.

        @param hostname The peer hostname, or empty to disable.
    */
    virtual void set_hostname(std::string_view hostname) = 0;

    /** Return a reference to the underlying stream.

        Provides access to the type-erased underlying stream for
        operations like cancellation or accessing native handles.

        @warning Do not reseat (assign to) the returned reference.
            The TLS implementation holds internal state bound to
            the original stream. Replacing it causes undefined
            behavior.

        @return Reference to the wrapped stream.
    */
    virtual capy::any_stream& next_layer() noexcept = 0;

    /** Return a const reference to the underlying stream.

        @return Const reference to the wrapped stream.
    */
    virtual capy::any_stream const& next_layer() const noexcept = 0;

    /** Return the name of the TLS backend.

        @return A string identifying the TLS implementation,
            such as "openssl" or "wolfssl".
    */
    virtual std::string_view name() const noexcept = 0;

    /** Return the ALPN protocol negotiated during the handshake.

        Application-Layer Protocol Negotiation selects a single
        application protocol (for example `"h2"` or `"http/1.1"`)
        during the TLS handshake, from the list supplied via
        @ref tls_context::set_alpn.

        @return The negotiated protocol, or an empty view. It is empty
        if no protocol was negotiated or ALPN was not offered. It is
        also empty if the handshake has not completed, or if the build
        lacks ALPN support.

        @par Thread Safety
        Safe to call after the handshake completes; not safe to call
        concurrently with a handshake or reset.
    */
    virtual std::string_view alpn_protocol() const noexcept
    {
        return {};
    } // LCOV_EXCL_LINE every concrete stream overrides this; the base default is never called

    /** Return the TLS session, for a later connection to resume.

        Only a client has a session to return, from when its handshake
        succeeds until `reset()`. The session returned stays valid after
        this stream is reset or destroyed.

        A TLS 1.3 server sends its sessions after the handshake, and the
        stream receives them only while it reads. Call this function after
        reading the server's response, or after `shutdown()`.

        @par Thread Safety
        Same as the class: call this from the strand that the stream's
        operations run in.

        @return The session, or an empty handle if there is none that a
        later connection could resume. The server may still decline it.

        @see @ref set_session
    */
    virtual tls_session session() const
    {
        return {};
    }

    /** Offer a saved session in the next handshake.

        If the server accepts the session, the handshake resumes it. If the
        server declines it, the handshake is a full one, as it is without a
        session. Call `session_reused()` to find out which.

        A resumed handshake relies on the checks that the original
        handshake made. It does not check the server's certificate, name,
        revocation status or OCSP staple again, or call the verify callback.
        A session is therefore offered only on the same backend, with the
        same `tls_context` and the same hostname. Copies of a context count
        as the same one. Otherwise the handshake is a full one.

        A session from a resumed connection relies on those same checks. A
        client that always resumes never checks the server again. To check
        it, connect without a session from time to time.

        Only the next handshake uses the session, and only in the client
        role. Until then it persists across `reset()`.

        If a handshake that offers a session fails, no stream offers that
        session again, or another that relies on the same checks. A retry
        therefore makes a full handshake. On WolfSSL, such a handshake can
        fail because the server now uses another TLS version, cipher suite or
        key exchange group.

        @param saved The session to offer, or an empty handle to offer none.

        @par Example
        @par !example set_session

        @see @ref session, @ref session_reused
    */
    // NOLINTNEXTLINE(performance-unnecessary-value-param) — overrides keep it
    virtual void set_session([[maybe_unused]] tls_session saved) {}

    /** Report whether the last handshake resumed a session.

        @return `true` if the last handshake succeeded by resuming an
        earlier session, in either role. `false` before a handshake
        succeeds and after `reset()`.

        @see @ref set_session
    */
    virtual bool session_reused() const noexcept
    {
        return false;
    }

protected:
    /// Default construct; a derived class supplies the session.
    tls_stream() = default;

    /** Perform the backend-specific decrypted read.

        Derived classes override this to perform TLS decryption and
        read operations. A TLS engine transfers one contiguous range
        per call. The caller's sequence therefore arrives as its first
        non-empty buffer, which the read treats as the whole request.
        A read that fills it reports no error. An error found after
        such a read is deferred to the next operation.

        @param buffer The first non-empty buffer of the caller's
        sequence, or an empty buffer if it has none.

        @return An awaitable yielding `(error_code,std::size_t)`.
    */
    virtual capy::task<capy::results<std::size_t>> do_read_some(
        capy::mutable_buffer buffer) = 0;

    /** Perform the backend-specific encrypted write.

        Derived classes override this to perform TLS encryption and
        write operations. A TLS engine transfers one contiguous range
        per call. The caller's sequence therefore arrives as its first
        non-empty buffer, which the write treats as the whole request.
        A write that consumes it reports no error. An error found after
        such a write is deferred to the next operation.

        @param buffer The first non-empty buffer of the caller's
        sequence, or an empty buffer if it has none.

        @return An awaitable yielding `(error_code,std::size_t)`.
    */
    virtual capy::task<capy::results<std::size_t>> do_write_some(
        capy::const_buffer buffer) = 0;
};

} // namespace boost::corosio

#endif
