//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNAL_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNAL_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <system_error>

namespace boost::corosio::detail {

// Forward declarations
class win_signals;
class win_signal;

// Maximum signal number supported
enum
{
    max_signal_number = 32
};

/** Signal wait operation state. */
struct signal_op : scheduler_op
{
    /// The awaitable's coroutine chain; see coro_op::cont.
    capy::coro_chain cont;
    capy::executor_ref d;
    /// Holds the owning set while this op sits in the scheduler queue.
    detail::object_ref keep;
    std::error_code* ec_out  = nullptr;
    int* signal_out          = nullptr;
    int signal_number        = 0;
    signal_op* next_in_queue = nullptr;
    win_signals* svc         = nullptr;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);

    signal_op() noexcept;
};

/** Per-signal registration tracking. */
struct signal_registration
{
    int signal_number                  = 0;
    win_signal* owner                  = nullptr;
    std::size_t undelivered            = 0;
    signal_registration* next_in_table = nullptr;
    signal_registration* prev_in_table = nullptr;
    signal_registration* next_in_set   = nullptr;
};

/** Signal set implementation for Windows.

    This class contains the state for a single signal_set, including
    registered signals and pending wait operation.

    @note Internal implementation detail. Users interact with signal_set class.
*/
class win_signal final
    : public signal_set::implementation
    , public intrusive_list<win_signal>::node
{
    friend class win_signals;

    win_signals& svc_;
    signal_registration* signals_ = nullptr;
    signal_op pending_op_;
    bool waiting_   = false;
    bool cancelled_ = false;

    /** Routes a stop request into the service's per-operation cancel.

        Deliberately NOT `cancel_wait`: that sets the sticky `cancelled_`
        latch, which belongs to `cancel()` and scopes to the whole set. A
        stop token scopes to one wait, so a late fire must be a no-op.
    */
    struct token_canceller
    {
        win_signal* self;
        void operator()() const noexcept;
    };

    /** Armed for the duration of one wait; see wait().

        Guarded by `stop_mutex_` so completion/cancellation paths can
        disarm concurrently with `destroy()`. Never acquire `stop_mutex_`
        while holding the service's mutex or `signal_state::mutex`, and
        never acquire it inside `token_canceller`: ~stop_callback blocks
        until a concurrently running callback returns, and that callback
        takes the service mutex.
    */
    mutable win_mutex stop_mutex_;
    std::optional<std::stop_callback<token_canceller>> stop_cb_;

    /** Set when a stop request arrives for the current wait.

        Closes the same lost-wakeup race Task 2 documents: the callback is
        armed before `start_wait` takes the lock, so a request landing in
        that window would otherwise be dropped and the wait would park
        forever. Distinct from the sticky per-set `cancelled_`.
    */
    bool token_cancelled_ = false;

public:
    explicit win_signal(win_signals& svc) noexcept;

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after `win_signals` is complete (needs `svc_.pool_`).
    void retire() noexcept override;

    /** Reset recycled state for reuse.

        @pre refs_ == 0, no registrations, no wait in flight.
    */
    void reuse() noexcept;

    std::coroutine_handle<> wait(
        capy::coro_chain&&,
        capy::executor_ref,
        std::stop_token,
        std::error_code*,
        int*) override;

    std::error_code add(int signal_number, signal_set::flags_t flags) override;
    std::error_code remove(int signal_number) override;
    std::error_code clear() override;
    void cancel() noexcept override;

    /// Arm the wait's stop callback. Must not be called under service locks.
    void arm_stop(std::stop_token const& token)
    {
        std::lock_guard<win_mutex> lock(stop_mutex_);
        stop_cb_.emplace(token, token_canceller{this});
    }

    /// Disarm the wait's stop callback. Must not be called under service locks.
    void disarm_stop() noexcept
    {
        std::lock_guard<win_mutex> lock(stop_mutex_);
        stop_cb_.reset();
    }

    /// Return true if a stop callback is currently armed.
    bool stop_armed() const noexcept
    {
        std::lock_guard<win_mutex> lock(stop_mutex_);
        return stop_cb_.has_value();
    }
};

inline void
win_signal::reuse() noexcept
{
    BOOST_COROSIO_ASSERT(signals_ == nullptr);
    BOOST_COROSIO_ASSERT(!waiting_);
    BOOST_COROSIO_ASSERT(!stop_cb_);
    cancelled_       = false;
    token_cancelled_ = false;
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNAL_HPP
