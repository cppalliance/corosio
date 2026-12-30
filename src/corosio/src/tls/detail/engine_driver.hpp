//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef SRC_TLS_DETAIL_ENGINE_DRIVER_HPP
#define SRC_TLS_DETAIL_ENGINE_DRIVER_HPP

#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_stream.hpp>

#include "src/tls/detail/engine_types.hpp"
#include "src/tls/detail/session_holder.hpp"

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/async_mutex.hpp>
#include <boost/capy/io/any_stream.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/io/write.hpp>

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

// This header is instantiated in both backends' TUs, whose vendor
// headers cannot coexist (WolfSSL's OpenSSL-compat layer clashes
// with genuine OpenSSL declarations on some builds); it must stay
// vendor-free.
#ifdef OPENSSL_VERSION_NUMBER
#error engine_driver.hpp must stay vendor-header-free
#endif
#ifdef WOLFSSL_VERSION
#error engine_driver.hpp must stay vendor-header-free
#endif

/*
    TLS Driver Architecture

    TLS layer wrapping an underlying stream (via any_stream). One
    read_some and one write_some may be in flight concurrently.

    Engine / Driver Split. The engine (each backend's detail/engine.hpp)
    owns the TLS session, its byte interface, and every library-result-
    to-error-code decision; it is synchronous and transport-free. This
    driver owns the transport, the per-direction claims, and all
    buffering, and loops on engine verdicts:

      1. Call eng_.perform(op, data, len)
      2. output_then_retry: flush pending ciphertext, then retry
      3. input: feed transport bytes into the engine, then retry
      4. done / output_then_done: flush if pending, report the
         (already mapped) ec

    Renegotiation causes cross-direction I/O: a read may need to
    write handshake data, a write may need to read. Each operation
    services whatever direction the engine requests.

    Full-Duplex Concurrency. rd_cm_ and wr_cm_ are separate transport
    claims: a read parked on the network cannot stall a concurrent
    write's flush, and vice versa. A cross-direction request (e.g. a
    read needing to flush queued handshake output) takes the other
    direction's claim itself.

    read_gen_ counts successful deposits into the engine. Each engine
    call snapshots it before running; if fill_input later finds the
    generation has moved (a concurrent operation's flush suspension let
    a deposit land in the meantime) it retries the engine instead of
    issuing a redundant transport read.

    The transport reads ciphertext straight into the engine's input
    staging via input_area(), so no driver-side buffer or deposit copy
    sits on the read path. The write path stays copy-based on purpose:
    ciphertext drained from the engine into out_buf_[0, out_len_) is
    decoupled from the engine's shared output staging, so a concurrent
    reader can still emit its own records (an alert, a key update) while
    a write is in flight. out_len_ holds only the abandoned tail a failed
    or canceled write kept for retry; the length being written is a local,
    never published, so a concurrent flush probe cannot mistake in-flight
    bytes for a tail and park on the write claim behind a healthy write.

    A read or write that fully satisfies the caller's buffer still owes
    a trailing flush (queued handshake or session-ticket output must
    reach the peer before the call can report success). The caller's
    buffer is the first non-empty buffer of its sequence, the only one
    a call transfers. If that flush fails, the transfer already
    succeeded, so the error is stashed in pending_flush_ec_ and surfaced
    by the next read, write, or shutdown call instead. When the buffer
    is the whole sequence the stream contract requires this, since it
    forbids a full count with an error. When later buffers hold bytes
    the contract would allow reporting the error now; deferring anyway
    keeps one rule for every sequence.
*/

namespace boost::corosio {

namespace detail {

/** The engine surface `engine_driver` drives.

    A synchronous, transport-free TLS record engine: `perform`
    advances one operation and returns a fully mapped verdict, while
    `put_input` / `get_output` shuttle wire bytes. The handshake
    hooks (`check_context`, `check_session`, `prepare`) let each
    backend gate and configure a handshake at the protocol-mandated
    points without the driver knowing the backend's session model.
    `save_session` and `offer_session` move a session between engines
    with the same `native_context`; the driver decides when that is safe.
*/
template<class Engine>
concept tls_engine = requires(
    Engine& e,
    Engine const& ce,
    engine_op op,
    void* buf,
    unsigned char const* in,
    unsigned char* out,
    std::size_t n,
    tls_context const& ctx,
    tls_role role,
    std::string const& hostname,
    std::string& alpn,
    void* session) {
    { e.perform(op, buf, n) } -> std::same_as<engine_result>;
    { e.put_input(in, n) } -> std::same_as<std::size_t>;
    { e.input_area() } -> std::same_as<std::pair<unsigned char*, std::size_t>>;
    { e.input_committed(n) };
    { ce.pending_output() } -> std::same_as<std::size_t>;
    { e.get_output(out, n) } -> std::same_as<std::size_t>;
    { ce.received_shutdown() } -> std::same_as<bool>;
    { ce.capture_alpn(alpn) };
    { e.reset() };
    { ce.check_context() } -> std::same_as<std::error_code>;
    { ce.check_session() } -> std::same_as<std::error_code>;
    { e.prepare(ctx, role, hostname) } -> std::same_as<std::error_code>;
    { ce.native_context() } -> std::same_as<void const*>;
    { ce.save_session() } -> std::same_as<std::shared_ptr<void>>;
    { e.offer_session(session) };
    { ce.session_reused() } -> std::same_as<bool>;
};

/** Coroutine driver shared by every TLS backend.

    Hosts the transport, the per-direction claims, the buffering, and
    the four operation loops; the engine type supplies all TLS
    mechanics. Each backend's stream impl instantiates this template
    with its own engine so the driver logic exists exactly once.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe.
*/
template<tls_engine Engine>
class engine_driver
{
    // Large enough to hold the largest possible TLS record.
    static constexpr std::size_t buffer_size_ = std::size_t{17} * 1024;

    // Operations hold a reference across their suspensions, so the
    // driver outlives the stream that created it until they finish.
    std::atomic<std::size_t> refs_{1};

    // Set when the stream is destroyed: no transport call may follow.
    std::atomic<bool> orphaned_{false};

    // Transport calls in flight. Once orphaned, the owned transport is
    // destroyed when this reaches zero: right away for a stream with no
    // call parked, so it never outlives its context waiting on an
    // operation nobody awaits.
    std::atomic<std::size_t> calls_{0};
    std::atomic<bool> transport_gone_{false};

    // The transport in owning mode; s_ refers to it without owning.
    tls_owned_transport owned_;
    capy::any_stream s_;
    tls_context ctx_;
    Engine eng_;

    // A handshake was attempted (successfully or not); the stream
    // must be reset before the next handshake.
    bool used_ = false;

    // Per-stream SNI/verification hostname, set via set_hostname().
    std::string hostname_;

    // ALPN protocol negotiated during the handshake (empty if none).
    std::string alpn_selected_;

    // Set via set_session(); the next handshake takes it.
    tls_session next_session_;

    // Where this connection's sessions come from, if the last handshake
    // succeeded as a client. A resumed connection has the origin of the
    // session it resumed, because it relies on the same checks.
    std::shared_ptr<session_origin const> session_origin_;

    // The last handshake succeeded by resuming a session.
    bool session_reused_ = false;

    std::vector<char> out_buf_;

    // One transport claim per direction so a parked reader cannot block
    // a writer's flush. read_gen_ counts deposits into the engine: each
    // operation captures it at its engine call and passes it to
    // fill_input, which retries the engine instead of issuing a stale
    // transport read when a deposit landed anywhere after the engine's
    // verdict (including during an intervening flush suspension).
    capy::async_mutex rd_cm_;
    capy::async_mutex wr_cm_;
    std::uint64_t read_gen_ = 0;

    // Engine ciphertext drained but not yet written: the abandoned
    // tail a failed or canceled transport write kept for retry.
    // Zero while a write is in flight (that length is a local).
    std::size_t out_len_ = 0;

    // Why the session can carry no data: the handshake failed, so the
    // peer was never authenticated (yet a TLS 1.3 server can already
    // encrypt). Reads and writes report it until reset().
    std::error_code handshake_ec_;

    // shutdown() was called: our close_notify is queued or sent, and
    // data after it would be silently discarded by the peer.
    bool shutdown_started_ = false;

    // A trailing flush that fails after the engine already accepted a
    // full payload cannot be reported alongside n == size (the stream
    // contract forbids error + full transfer, and capy::write's
    // composed loop discards ec exactly in that case); the error is
    // held here and surfaced by the next operation instead.
    std::error_code pending_flush_ec_;

    capy::task<std::error_code> flush_output()
    {
        if (eng_.pending_output() == 0 && out_len_ == 0)
            co_return std::error_code{};

        auto [lec] = co_await wr_cm_.lock();
        if (lec)
            co_return lec;
        capy::async_mutex::lock_guard wr_guard(&wr_cm_);

        // Drain under the claim so records reach the wire in engine
        // order even when both directions produce output.
        while (eng_.pending_output() > 0 || out_len_ > 0)
        {
            if (orphaned())
                co_return make_error_code(capy::error::canceled);

            // Take the abandoned tail (from an earlier failed write in
            // this loop or a prior flush) into a local and append fresh
            // engine ciphertext behind it, preserving record order.
            // out_len_ drops to zero for the duration of the write: the
            // in-flight length lives only in `n`, so a concurrent flush
            // probe never sees these bytes as a tail and never parks on
            // the write claim behind a healthy write.
            std::size_t n = out_len_;
            out_len_      = 0;
            if (n < out_buf_.size())
                n += eng_.get_output(
                    reinterpret_cast<unsigned char*>(out_buf_.data()) + n,
                    out_buf_.size() - n);
            // The loop guard just confirmed pending bytes exist, so a
            // drain failure here is unreachable in practice; fail loudly
            // rather than silently drop already-accepted ciphertext.
            if (n == 0) // LCOV_EXCL_LINE unreachable: pending bytes confirmed
                co_return make_error_code(
                    std::errc::
                        no_buffer_space); // LCOV_EXCL_LINE unreachable: transport returned 0 with no error unreachable: pending bytes confirmed
            // capy::write's loop, with the stream's destruction checked
            // between partial writes: once orphaned, the transport is
            // no longer this driver's to write to.
            std::error_code ec;
            std::size_t wn = 0;
            while (wn < n)
            {
                transport_call call(*this);
                if (!call)
                {
                    ec = make_error_code(capy::error::canceled);
                    break;
                }
                auto [wec, k] = co_await s_.write_some(
                    capy::const_buffer(out_buf_.data() + wn, n - wn));
                call.end();
                wn += k;
                if (wn < n && wec)
                {
                    ec = wec;
                    break;
                }
                if (k == 0 && !wec)
                {
                    ec = make_error_code(std::errc::no_buffer_space);
                    break;
                }
                if (wn < n && orphaned())
                {
                    ec = make_error_code(capy::error::canceled);
                    break;
                }
            }
            if (ec)
            {
                // wn bytes already reached the peer; keep only the unsent
                // remainder so a post-cancellation flush retry resends
                // neither the delivered prefix nor loses the rest.
                std::memmove(out_buf_.data(), out_buf_.data() + wn, n - wn);
                out_len_ = n - wn;
                co_return ec;
            }
        }
        co_return std::error_code{};
    }

    // Flushes on a fatal/alert exit path: the engine may have queued a
    // close_notify or alert that should still reach the peer, but a
    // caller already reporting the triggering error cannot also report
    // this flush's own failure. flush_output() itself no-ops when
    // nothing is pending.
    capy::task<void> best_effort_flush()
    {
        std::ignore = co_await flush_output();
    }

    // gen is the caller's read_gen_ snapshot from its engine call; a
    // later snapshot would miss deposits landing while the caller's
    // flush_output was suspended.
    capy::task<std::error_code> fill_input(std::uint64_t gen)
    {
        // Input already arrived since the engine's verdict; retry the
        // engine rather than queue behind a re-parked reader.
        if (read_gen_ != gen)
            co_return std::error_code{};

        auto [lec] = co_await rd_cm_.lock();
        if (lec)
            co_return lec;
        capy::async_mutex::lock_guard rd_guard(&rd_cm_);

        // Input arrived while we queued for the claim; the caller's
        // engine retry consumes it.
        if (read_gen_ != gen)
            co_return std::error_code{};

        if (orphaned())
            co_return make_error_code(capy::error::canceled);

        // Read the transport straight into the engine's input staging:
        // input_area() hands back the contiguous writable run, so no
        // staging buffer or deposit copy sits between the socket and the
        // engine.
        auto [dst, cap] = eng_.input_area();
        // The staging is full while the caller still wants input: its own
        // engine retry must decrypt the staged record to free space, so
        // report success to re-run it rather than issue a zero-length read.
        if (cap == 0)
            co_return std::error_code{};

        transport_call call(*this);
        if (!call)
            co_return make_error_code(capy::error::canceled);
        auto [ec, n] = co_await s_.read_some(capy::mutable_buffer(dst, cap));
        call.end();

        // The stream went away while the read was parked; its result
        // belongs to no one.
        if (orphaned())
            co_return make_error_code(capy::error::canceled);

        // ReadStream permits n>0 alongside ec (IOCP forwards
        // bytes_transferred on failed completions; a canceled read can
        // likewise deliver bytes); commit whatever arrived before
        // surfacing ec, or the record stream loses wire bytes the
        // transport already handed over.
        if (n > 0)
        {
            eng_.input_committed(n);
            ++read_gen_;
            co_return ec;
        }

        if (ec)
            co_return ec;

        // The transport delivered nothing without an error, so it cannot
        // make progress: fail loudly rather than spin the engine's input
        // retry against a staging that will never fill.
        co_return make_error_code(
            std::errc::
                no_buffer_space); // LCOV_EXCL_LINE unreachable: staging cannot stay empty
    }

    void destroy_transport() noexcept
    {
        if (transport_gone_.exchange(true, std::memory_order_acq_rel))
            return;
        auto const owned = std::exchange(owned_, tls_owned_transport{});
        if (owned.destroy)
            owned.destroy(owned.p);
    }

    // Return false once orphaned: the transport may already be gone.
    // The orphan check follows the count's increment, pairing with
    // orphan()'s store-then-load, so one side always sees the other.
    bool begin_transport_call() noexcept
    {
        calls_.fetch_add(1, std::memory_order_seq_cst);
        if (!orphaned_.load(std::memory_order_seq_cst))
            return true;
        end_transport_call();
        return false;
    }

    void end_transport_call() noexcept
    {
        if (calls_.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            orphaned_.load(std::memory_order_seq_cst))
            destroy_transport();
    }

    // A transport call that also ends when its frame is unwound while
    // parked, so the count never pins an orphaned transport.
    class transport_call
    {
        engine_driver* d_;

    public:
        ~transport_call()
        {
            end();
        }

        explicit transport_call(engine_driver& d) noexcept
            : d_(d.begin_transport_call() ? &d : nullptr)
        {
        }

        transport_call(transport_call const&)            = delete;
        transport_call& operator=(transport_call const&) = delete;

        explicit operator bool() const noexcept
        {
            return d_ != nullptr;
        }

        void end() noexcept
        {
            if (d_)
                std::exchange(d_, nullptr)->end_transport_call();
        }
    };

    // A prior read/write already reported its full transfer as success;
    // the trailing flush error it deferred surfaces on the next call
    // instead. Each entry point takes it exactly once.
    std::error_code take_pending_flush_ec() noexcept
    {
        std::error_code ec = pending_flush_ec_;
        pending_flush_ec_  = {};
        return ec;
    }

public:
    /** Construct a driver over a transport stream.

        The driver starts with one reference, the creating stream's.

        @param s The transport.
        @param owned The transport `s` refers to, when the stream owns
        it; the driver destroys it on @ref orphan.
        @param ctx The TLS context handed to the engine's handshake
        preparation.
    */
    engine_driver(
        capy::any_stream s, tls_owned_transport owned, tls_context ctx)
        : owned_(owned)
        , s_(std::move(s))
        , ctx_(std::move(ctx))
    {
        out_buf_.resize(buffer_size_);
    }

    ~engine_driver()
    {
        destroy_transport();
    }

    engine_driver(engine_driver const&)            = delete;
    engine_driver& operator=(engine_driver const&) = delete;

    /// Add a reference for an operation in flight.
    void add_ref() noexcept
    {
        refs_.fetch_add(1, std::memory_order_relaxed);
    }

    /// Drop a reference; return true if it was the last.
    bool release_ref() noexcept
    {
        return refs_.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

    /** Detach the driver from its destroyed stream.

        Operations still in flight finish as canceled without touching
        the transport again. An owned transport is destroyed now when
        no transport call is parked on it; otherwise it is told to
        cancel, if it can, and destroyed when the last parked call
        returns.
    */
    void orphan() noexcept
    {
        // Counted as a call itself, so a parked call returning meanwhile
        // cannot destroy the transport under the cancel.
        calls_.fetch_add(1, std::memory_order_seq_cst);
        orphaned_.store(true, std::memory_order_seq_cst);
        if (owned_.cancel)
            owned_.cancel(owned_.p);
        end_transport_call();
    }

    /// Cancel the owned transport's pending operations, if it can.
    void cancel_transport() noexcept
    {
        if (!begin_transport_call())
            return;
        if (owned_.cancel)
            owned_.cancel(owned_.p);
        end_transport_call();
    }

    /// Return true once the stream has been destroyed.
    bool orphaned() const noexcept
    {
        return orphaned_.load(std::memory_order_acquire);
    }

    /// Return the transport.
    capy::any_stream& stream() noexcept
    {
        return s_;
    }

    /// Return the transport.
    capy::any_stream const& stream() const noexcept
    {
        return s_;
    }

    /// Return the engine for backend-specific setup.
    Engine& engine() noexcept
    {
        return eng_;
    }

    /// Return the TLS context this driver was constructed with.
    tls_context const& context() const noexcept
    {
        return ctx_;
    }

    /// Set the hostname applied to the next client handshake.
    void set_hostname(std::string_view hostname)
    {
        hostname_ = hostname;
    }

    /// Return the ALPN protocol negotiated by the last handshake.
    std::string_view alpn_protocol() const noexcept
    {
        return alpn_selected_;
    }

    /// Return the session for a later handshake to resume, if any.
    tls_session session() const
    {
        if (!session_origin_ ||
            session_origin_->failed.load(std::memory_order_relaxed))
            return {};
        auto native = eng_.save_session();
        if (!native)
            return {};
        return tls_session_access::make(
            std::make_shared<session_holder const>(
                session_origin_, std::move(native)));
    }

    /// Set the session that the next client handshake offers.
    void set_session(tls_session saved) noexcept
    {
        next_session_ = std::move(saved);
    }

    /// Return true if the last handshake resumed a session.
    bool session_reused() const noexcept
    {
        return session_reused_;
    }

    /// Reset the engine and every per-connection driver state.
    void reset()
    {
        eng_.reset();

        out_len_ = 0;

        alpn_selected_.clear();
        session_origin_.reset();
        session_reused_   = false;
        pending_flush_ec_ = {};
        handshake_ec_     = {};
        shutdown_started_ = false;
        used_             = false;
    }

    capy::task<capy::results<std::size_t>>
    do_read_some(capy::mutable_buffer buf)
    {
        if (handshake_ec_)
            co_return {handshake_ec_, 0};
        if (auto ec = take_pending_flush_ec())
            co_return {ec, 0};

        if (buf.size() == 0)
            co_return {std::error_code{}, 0};

        std::error_code ec;
        std::size_t total_read = 0;

        char* const dest = static_cast<char*>(buf.data());
        // Clamp for the engines' int-sized transfer API: a >=2 GiB
        // buffer becomes a partial read, never a truncated length.
        int const remaining = static_cast<int>(
            (std::min)(buf.size(),
                       std::size_t((std::numeric_limits<int>::max)())));

        // Exits by co_return: success after the first transferred
        // chunk, or any terminal error.
        while (true)
        {
            auto const gen = read_gen_;
            auto r         = eng_.perform(
                engine_op::read, dest, static_cast<std::size_t>(remaining));

            if (r.ec)
            {
                // Terminal, already mapped by the engine. eof (a
                // received close_notify) arrives as a plain done:
                // it queues no output, so no flush is needed.
                if (r.want == engine_want::output_then_done)
                    co_await best_effort_flush();
                co_return {r.ec, total_read};
            }

            if (r.want == engine_want::done ||
                r.want == engine_want::output_then_done)
            {
                total_read += r.bytes;

                // r.bytes > 0 already satisfies ReadStream's "at
                // least one byte transferred" success condition;
                // report now rather than loop for more (another
                // engine call could park on input). out_len_ > 0
                // covers a retained tail the engine cannot see.
                if (r.want == engine_want::output_then_done || out_len_ > 0)
                    ec = co_await flush_output();
                if (ec && total_read == buf.size())
                {
                    // First failure wins: concurrent directions share
                    // one transport failure domain; the earliest
                    // error is the meaningful one.
                    if (!pending_flush_ec_)
                        pending_flush_ec_ = ec;
                    ec = {};
                }
                co_return {ec, total_read};
            }

            if (r.want == engine_want::output_then_retry)
            {
                ec = co_await flush_output();
                if (ec)
                    co_return {ec, total_read};
                continue;
            }

            // want == input. Flush first: a retained tail (an
            // earlier failed write) may hold bytes the peer needs
            // before it will send more; no-op when nothing pends.
            ec = co_await flush_output();
            if (ec)
                co_return {ec, total_read};

            ec = co_await fill_input(gen);
            if (ec)
            {
                ec = map_fill_error(
                    engine_op::read, ec, eng_.received_shutdown());
                co_return {ec, total_read};
            }
        }
    }

    capy::task<capy::results<std::size_t>> do_write_some(capy::const_buffer buf)
    {
        if (handshake_ec_)
            co_return {handshake_ec_, 0};
        if (shutdown_started_)
            co_return {make_error_code(std::errc::broken_pipe), 0};
        if (auto ec = take_pending_flush_ec())
            co_return {ec, 0};

        if (buf.size() == 0)
            co_return {std::error_code{}, 0};

        std::error_code ec;
        std::size_t total_written = 0;

        // The engine only reads through this pointer for a write
        // op; the cast satisfies perform's single transfer
        // signature.
        void* const src = const_cast<void*>(buf.data());
        // Clamp for the engines' int-sized transfer API: a >=2 GiB
        // buffer becomes a partial write, never a truncated length.
        int const remaining = static_cast<int>(
            (std::min)(buf.size(),
                       std::size_t((std::numeric_limits<int>::max)())));

        // Exits by co_return: success after the first transferred
        // chunk, or any terminal error.
        while (true)
        {
            auto const gen = read_gen_;
            auto r         = eng_.perform(
                engine_op::write, src, static_cast<std::size_t>(remaining));

            if (r.ec)
            {
                // Terminal, already mapped. eof means the peer's
                // close_notify WAS received (an announced close);
                // it arrives as a plain done and needs no flush.
                if (r.want == engine_want::output_then_done)
                    co_await best_effort_flush();
                co_return {r.ec, total_written};
            }

            if (r.want == engine_want::done ||
                r.want == engine_want::output_then_done)
            {
                total_written += r.bytes;

                // r.bytes > 0 already satisfies WriteStream's "at
                // least one byte transferred" success condition;
                // report now rather than loop for more. out_len_ > 0
                // covers a retained tail the engine cannot see.
                if (r.want == engine_want::output_then_done || out_len_ > 0)
                    ec = co_await flush_output();
                if (ec && total_written == buf.size())
                {
                    // First failure wins: concurrent directions share
                    // one transport failure domain; the earliest
                    // error is the meaningful one.
                    if (!pending_flush_ec_)
                        pending_flush_ec_ = ec;
                    ec = {};
                }
                co_return {ec, total_written};
            }

            if (r.want == engine_want::output_then_retry)
            {
                ec = co_await flush_output();
                if (ec)
                    co_return {ec, total_written};
                continue;
            }

            // want == input: a write can need a read mid-rekey; the
            // transport eof this surfaces means the same thing it
            // means on the read path, so map it the same way. Flush
            // first for the same retained-tail reason as the read
            // path.
            ec = co_await flush_output();
            if (ec)
                co_return {ec, total_written};

            ec = co_await fill_input(gen);
            if (ec)
            {
                ec = map_fill_error(
                    engine_op::write, ec, eng_.received_shutdown());
                co_return {ec, total_written};
            }
        }
    }

    capy::task<capy::results<>> do_handshake(tls_role role)
    {
        // Taken, so that no later handshake offers it.
        tls_session const saved = std::exchange(next_session_, {});
        std::shared_ptr<session_origin const> offered;
        auto [ec] = co_await handshake_loop(role, saved, offered);
        if (ec)
        {
            handshake_ec_ = ec;
            // The server may fail each handshake that offers this session, or
            // another from the same origin. RFC 5077 section 3.2 also has
            // clients delete such a ticket.
            if (offered)
                offered->failed.store(true, std::memory_order_relaxed);
        }
        co_return {ec};
    }

    // Offer the session if a resumed handshake may rely on its checks.
    // Return its origin, or null if it was not offered.
    std::shared_ptr<session_origin const> offer_session(
        tls_session const& saved, tls_role role, std::string const& hostname)
    {
        auto const* holder = tls_session_access::get(saved);
        if (!holder || role != tls_role::client ||
            holder->origin->native_context != eng_.native_context() ||
            holder->origin->hostname != hostname ||
            holder->origin->failed.load(std::memory_order_relaxed))
            return nullptr;
        eng_.offer_session(holder->native.get());
        return holder->origin;
    }

    capy::task<capy::results<>> handshake_loop(
        tls_role role,
        tls_session const& saved,
        std::shared_ptr<session_origin const>& offered)
    {
        // Refuse the handshake while the engine's configuration is
        // unusable, before consuming any per-connection state.
        if (auto cec = eng_.check_context())
            co_return {cec};

        if (used_)
            reset();

        // reset() may not have restored a usable session; refuse to
        // hand out a handshake on it.
        if (auto sec = eng_.check_session())
            co_return {sec};

        // A failed attempt leaves the session in a dead state; any
        // attempt, not just a completed handshake, consumes the stream
        // so the next handshake() starts fresh.
        used_ = true;

        // A copy, so that set_hostname() cannot change it mid-handshake.
        std::string const hostname = hostname_;
        if (auto pec = eng_.prepare(ctx_, role, hostname))
            co_return {pec};
        offered = offer_session(saved, role, hostname);

        auto const op = role == tls_role::client ? engine_op::handshake_client
                                                 : engine_op::handshake_server;

        std::error_code ec;

        while (true)
        {
            auto const gen = read_gen_;
            auto r         = eng_.perform(op, nullptr, 0);

            if (r.ec)
            {
                if (r.want == engine_want::output_then_done)
                    co_await best_effort_flush();
                co_return {r.ec};
            }

            if (r.want == engine_want::done ||
                r.want == engine_want::output_then_done)
            {
                eng_.capture_alpn(alpn_selected_);
                ec = co_await flush_output();
                if (!ec)
                {
                    session_reused_ = eng_.session_reused();
                    if (role == tls_role::client)
                        session_origin_ = session_reused_
                            ? offered
                            : std::make_shared<session_origin const>(
                                  ctx_, eng_.native_context(), hostname);
                }
                co_return {ec};
            }

            if (r.want == engine_want::output_then_retry)
            {
                // Must flush (e.g. ClientHello) before reading the
                // peer's reply.
                ec = co_await flush_output();
                if (ec)
                    co_return {ec};
                continue;
            }

            // want == input. The flush is a no-op unless a retained
            // tail pends; the fill error passes through map_fill_error
            // unchanged (no close is clean before the session is
            // established).
            ec = co_await flush_output();
            if (ec)
                co_return {ec};

            ec = co_await fill_input(gen);
            if (ec)
            {
                ec = map_fill_error(op, ec, eng_.received_shutdown());
                co_return {ec};
            }
        }
    }

    capy::task<capy::results<>> do_shutdown()
    {
        if (handshake_ec_)
            co_return {handshake_ec_};
        shutdown_started_ = true;
        if (auto ec = take_pending_flush_ec())
            co_return {ec};

        std::error_code ec;

        while (true)
        {
            auto const gen = read_gen_;
            auto r         = eng_.perform(engine_op::shutdown, nullptr, 0);

            if (r.ec)
            {
                if (r.want == engine_want::output_then_done)
                    co_await best_effort_flush();
                co_return {r.ec};
            }

            if (r.want == engine_want::done ||
                r.want == engine_want::output_then_done)
            {
                // Covers both the bidirectional-complete result and the
                // engine's shutdown-after-close success mapping.
                ec = co_await flush_output();
                co_return {ec};
            }

            if (r.want == engine_want::output_then_retry)
            {
                // Sends our close_notify before parking for the peer's.
                ec = co_await flush_output();
                if (ec)
                    co_return {ec};
                continue;
            }

            // want == input: awaiting the peer's close_notify. It may
            // already have been deposited (and consumed by a concurrent
            // reader) during a flush; fill_input then returns without
            // reading and the loop retries the engine instead of parking.
            ec = co_await flush_output();
            if (ec)
                co_return {ec};

            ec = co_await fill_input(gen);
            if (ec)
            {
                ec = map_fill_error(
                    engine_op::shutdown, ec, eng_.received_shutdown());
                co_return {ec};
            }
        }
    }
};

/** A reference to a TLS stream's driver held by an operation.

    Taken when the operation is created, so a stream destroyed or
    moved before the operation is awaited or finishes leaves its
    driver alive until the operation lets go.

    @tparam Impl The stream's implementation, derived from
        @ref engine_driver.
*/
template<class Impl>
class driver_ref
{
    Impl* p_;

public:
    /// Construct, adding a reference to @p p.
    explicit driver_ref(Impl* p) noexcept : p_(p)
    {
        p_->add_ref();
    }

    /// Construct by taking @p other's reference.
    driver_ref(driver_ref&& other) noexcept
        : p_(std::exchange(other.p_, nullptr))
    {
    }

    driver_ref(driver_ref const&)            = delete;
    driver_ref& operator=(driver_ref const&) = delete;
    driver_ref& operator=(driver_ref&&)      = delete;

    /// Destroy, deleting the driver if this was its last reference.
    ~driver_ref()
    {
        if (p_ && p_->release_ref())
            delete p_;
    }

    /// Return the driver.
    Impl* operator->() const noexcept
    {
        return p_;
    }
};

/// Read through a driver an operation keeps alive.
template<class Impl>
capy::task<capy::results<std::size_t>>
driver_read_some(
    driver_ref<Impl> d,
    capy::mutable_buffer buffer)
{
    co_return co_await d->do_read_some(buffer);
}

/// Write through a driver an operation keeps alive.
template<class Impl>
capy::task<capy::results<std::size_t>>
driver_write_some(
    driver_ref<Impl> d,
    capy::const_buffer buffer)
{
    co_return co_await d->do_write_some(buffer);
}

/// Handshake through a driver an operation keeps alive.
template<class Impl>
capy::task<capy::results<>>
driver_handshake(driver_ref<Impl> d, tls_role role)
{
    co_return co_await d->do_handshake(role);
}

/// Shut down through a driver an operation keeps alive.
template<class Impl>
capy::task<capy::results<>>
driver_shutdown(driver_ref<Impl> d)
{
    co_return co_await d->do_shutdown();
}

} // namespace detail

} // namespace boost::corosio

#endif
