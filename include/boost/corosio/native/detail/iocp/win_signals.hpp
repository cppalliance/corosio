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

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNALS_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNALS_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/native/detail/iocp/win_signal.hpp>

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/capy/error.hpp>

#include <csignal>
#include <coroutine>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include <signal.h>

/*
    Windows Signal Implementation - Header
    ======================================

    This header declares the internal types for Windows signal handling.

    Key Differences from POSIX:
      - Uses C runtime signal() instead of sigaction() (Windows has no sigaction)
      - Only `none` and `dont_care` flags are supported; other flags return
        `operation_not_supported` (Windows has no equivalent to SA_* flags)
      - Windows resets handler to SIG_DFL after each signal, so we must re-register
      - Only supports: SIGINT, SIGTERM, SIGABRT, SIGFPE, SIGILL, SIGSEGV
      - max_signal_number is 32 (vs 64 on Linux)

    The data structures mirror the POSIX implementation for consistency:
      - signal_op, signal_registration, win_signal, win_signals

    Threading note: Windows signal handling is synchronous (runs on faulting
    thread), so we can safely acquire locks in the signal handler. This differs
    from POSIX where the handler must be async-signal-safe.
*/

/*
    Windows Signal Handling Implementation
    ======================================

    This file implements POSIX-style signal handling on Windows, integrated with
    the IOCP scheduler. Windows lacks native async signal support, so we use the
    C standard library's signal() function and manually bridge signals into the
    completion-based I/O model.

    Architecture Overview
    ---------------------

    Three layers manage signal registrations:

    1. signal_state (global singleton)
       - Tracks the global service list and per-signal registration counts
       - Owns the mutex that protects signal handler installation/removal
       - Multiple execution_contexts share this; each gets a win_signals entry

    2. win_signals (one per execution_context)
       - Maintains registrations_[] table indexed by signal number
       - Each slot is a doubly-linked list of all signal_registrations for that signal
       - Also owns a recycling pool of all win_signal objects it owns

    3. win_signal (one per signal_set)
       - Owns a singly-linked list (sorted by signal number) of signal_registrations
       - Contains the pending_op_ used for wait operations

    The signal_registration struct links these together:
       - next_in_set / (implicit via sorted order): links registrations within one signal_set
       - prev_in_table / next_in_table: links registrations for the same signal across sets

    Signal Delivery Flow
    --------------------

    1. corosio_signal_handler() (C handler, must be async-signal-safe)
       - Called by the OS when a signal arrives
       - Delegates to deliver_signal()

    2. deliver_signal() broadcasts to all win_signals services:
       - Under state->mutex, re-registers corosio_signal_handler() if registrations
         remain (Windows resets to SIG_DFL on delivery)
       - If a signal_set is waiting (impl->waiting_ == true), complete it immediately
         by posting the signal_op to the scheduler
       - Otherwise, increment reg->undelivered to queue the signal for later

    3. start_wait() checks for queued signals first:
       - If undelivered > 0, consume one and post immediate completion
       - Otherwise, set waiting_ = true and call work_started() to keep context alive

    Locking Protocol
    ----------------

    Two mutex levels exist (must be acquired in this order to avoid deadlock):
       1. signal_state::mutex - protects handler registration and service list
       2. win_signals::mutex_ - protects per-service registration tables and wait state

    deliver_signal() acquires both locks because it iterates the global service list
    and modifies per-service state.

    Work Tracking
    -------------

    When waiting for a signal:
       - start_wait() calls sched_.work_started() to keep io_context::run() alive
       - signal_op::svc is set to point to the service
       - signal_op::operator()() calls work_finished() after resuming the coroutine

    If a signal was already queued (undelivered > 0), no work tracking is needed
    because completion is posted immediately.

    Signal Flags
    ------------

    Windows only supports `none` and `dont_care` flags. Any other flags
    (restart, no_child_stop, etc.) return `operation_not_supported`. The
    C runtime signal() function has no equivalent to sigaction() flags
    like SA_RESTART or SA_NOCLDSTOP.
*/

namespace boost::corosio::detail {

class win_scheduler;

/** Windows signal management service.

    This service owns all signal set implementations and coordinates
    their lifecycle. It provides:

    - Signal implementation allocation and deallocation
    - Signal registration via the C runtime signal() function
    - Global signal state management
    - Graceful shutdown - destroys all implementations when io_context stops

    @par Thread Safety
    All public member functions are thread-safe.

    @note Only available on Windows platforms.
*/
class BOOST_COROSIO_DECL win_signals final
    : public capy::execution_context::service
    , public io_object::io_service
{
    friend class win_signal;

public:
    using key_type = win_signals;

    io_object::implementation* construct() override;

    void destroy(io_object::implementation* p) override
    {
        auto& impl = static_cast<win_signal&>(*p);
        impl.clear();
        impl.disarm_stop();
        impl.cancel();
        release(&impl);
    }

    /** Construct the signal service.

        @param ctx Reference to the owning execution_context.
    */
    explicit win_signals(capy::execution_context& ctx);

    /** Destroy the signal service. */
    ~win_signals();

    win_signals(win_signals const&)            = delete;
    win_signals& operator=(win_signals const&) = delete;

    /** Shut down the service.

        Gives every registration its live implementations still hold
        back to the process-global table. The implementations are
        freed when their handles release them, or when the service is
        destroyed if a handle outlives it.
    */
    void shutdown() override;


    /** Add a signal to a signal set.

        @param impl The signal implementation to modify.
        @param signal_number The signal to register.
        @param flags The flags to apply (ignored on Windows).
        @return Success, or an error.
    */
    std::error_code
    add_signal(win_signal& impl, int signal_number, signal_set::flags_t flags);

    /** Remove a signal from a signal set.

        @param impl The signal implementation to modify.
        @param signal_number The signal to unregister.
        @return Success, or an error.
    */
    std::error_code remove_signal(win_signal& impl, int signal_number);

    /** Remove all signals from a signal set.

        @param impl The signal implementation to clear.
        @return Success, or an error.
    */
    std::error_code clear_signals(win_signal& impl);

    /** Cancel pending wait operations.

        @param impl The signal implementation to cancel.
    */
    void cancel_wait(win_signal& impl) noexcept;

    /** Cancel an in-flight wait on behalf of a stop token.

        Identical to @ref cancel_wait except that it does not set the
        sticky `cancelled_` latch: a stop token scopes to one operation,
        so a request arriving after the wait completed must do nothing.
    */
    void cancel_wait_token(win_signal& impl) noexcept;

    /** Clear the per-operation stop flag before a new wait arms.

        Lives here rather than on the implementation because the mutex is
        the service's; the service is a friend of `win_signal`, not the
        reverse.
    */
    void reset_token_cancel(win_signal& impl) noexcept
    {
        std::lock_guard<win_mutex> lock(mutex_);
        impl.token_cancelled_ = false;
    }

    /** Start a wait operation.

        @param impl The signal implementation.
        @param op The operation to start.
    */
    void start_wait(win_signal& impl, signal_op* op);

    /** Deliver a signal to all registered handlers.

        Called from the signal handler.

        @param signal_number The signal that occurred.
    */
    static void deliver_signal(int signal_number);

    /** Notify scheduler of pending work. */
    void work_started() noexcept;

    /** Notify scheduler that work completed. */
    void work_finished() noexcept;

    /** Post an operation for completion. */
    void post(signal_op* op);

private:
    static void add_service(win_signals* service);
    static void remove_service(win_signals* service);

    win_scheduler& sched_;
    BOOST_COROSIO_MSVC_WARNING_PUSH
    BOOST_COROSIO_MSVC_WARNING_DISABLE(4251) // detail:: members, dll-interface
    win_mutex mutex_;
    object_pool<win_signal> pool_;
    BOOST_COROSIO_MSVC_WARNING_POP

    // Per-signal registration table for this service
    signal_registration* registrations_[max_signal_number];

    // Linked list of services for global signal delivery
    win_signals* next_ = nullptr;
    win_signals* prev_ = nullptr;
};

//
// Global signal state
//

namespace signal_detail {

struct signal_state
{
    std::mutex mutex;
    win_signals* service_list                         = nullptr;
    std::size_t registration_count[max_signal_number] = {};
};

BOOST_COROSIO_DECL signal_state* get_signal_state();

// C signal handler. Note: On POSIX this would need to be async-signal-safe,
// but Windows signal handling is synchronous (runs on the faulting thread)
// so we can safely acquire locks here.
extern "C" inline void
corosio_signal_handler(int signal_number)
{
    win_signals::deliver_signal(signal_number);
}

} // namespace signal_detail

//
// signal_op
//

inline signal_op::signal_op() noexcept : scheduler_op(&do_complete) {}

inline void
signal_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<signal_op*>(base);
    // Embedded in win_signal: copied out below before the queued
    // reference can drop, and nothing touches op afterwards.
    auto keep = std::move(op->keep);

    if (!owner)
    {
        // The held reference outlives the destroy: the coroutine may
        // own the set this op is embedded in.
        auto* service = std::exchange(op->svc, nullptr);
        if (keep)
            static_cast<win_signal*>(keep.get())->disarm_stop();
        auto dc = std::move(op->cont);
        dc.reset();
        if (service)
            service->work_finished();
        return;
    }

    if (op->ec_out)
        *op->ec_out = {};
    if (op->signal_out)
        *op->signal_out = op->signal_number;

    auto* service = op->svc;
    op->svc       = nullptr;
    auto c        = std::move(op->cont);
    auto ex       = op->d;

    if (keep)
        static_cast<win_signal*>(keep.get())->disarm_stop();

    // A handler that throws has still consumed the service's work.
    struct finish_on_exit
    {
        decltype(service) svc;
        ~finish_on_exit()
        {
            if (svc)
                svc->work_finished();
        }
    } on_exit{service};

    dispatch_coro(ex, std::move(c)).resume();
}

//
// win_signal
//

inline win_signal::win_signal(win_signals& svc) noexcept : svc_(svc) {}

inline std::coroutine_handle<>
win_signal::wait(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    std::stop_token token,
    std::error_code* ec,
    int* signal_out)
{
    pending_op_.cont          = std::move(cont);
    pending_op_.d             = d;
    pending_op_.ec_out        = ec;
    pending_op_.signal_out    = signal_out;
    pending_op_.signal_number = 0;

    // Disarm any callback left over from a previous wait before doing
    // anything else, including the early return below: otherwise that
    // path leaves this object owning a callback it no longer uses.
    // Outside start_wait's lock on purpose: ~stop_callback blocks until a
    // concurrently running callback returns, and that callback takes the
    // service mutex.
    disarm_stop();

    // Check for immediate cancellation
    if (token.stop_requested())
    {
        if (ec)
            *ec = make_error_code(capy::error::canceled);
        if (signal_out)
            *signal_out = 0;
        // Posted, never resumed inline: this is the caller's own
        // suspend, and a loop of such waits would nest frames.
        d.post(std::move(pending_op_.cont));
        return std::noop_coroutine();
    }

    // Clearing the flag before arming is load-bearing: reset_token_cancel
    // must run immediately before emplace, not before the early return
    // above.
    svc_.reset_token_cancel(*this);
    if (token.stop_possible())
        arm_stop(token);

    svc_.start_wait(*this, &pending_op_);
    // Every completion -- delivery, cancel() or a stop request -- is
    // posted, so the waiter never resumes inline from here.
    return std::noop_coroutine();
}

inline std::error_code
win_signal::add(int signal_number, signal_set::flags_t flags)
{
    return svc_.add_signal(*this, signal_number, flags);
}

inline std::error_code
win_signal::remove(int signal_number)
{
    return svc_.remove_signal(*this, signal_number);
}

inline std::error_code
win_signal::clear()
{
    return svc_.clear_signals(*this);
}

inline void
win_signal::cancel() noexcept
{
    svc_.cancel_wait(*this);
}

//
// win_signals
//

inline win_signals::win_signals(capy::execution_context& ctx)
    : sched_(ctx.use_service<win_scheduler>())
{
    for (int i = 0; i < max_signal_number; ++i)
        registrations_[i] = nullptr;

    add_service(this);
}

inline win_signals::~win_signals()
{
    remove_service(this);
}

inline void
win_signals::shutdown()
{
    // Each visited impl is pinned with acquire() so a handle
    // destroy() racing this walk cannot free it mid-walk. The
    // matching release() runs after the locks drop: if that handle's
    // destroy() raced in, this release() is the last one, and
    // ~win_signal destroys an armed stop_cb_ whose ~stop_callback
    // waits on a token_canceller that takes mutex_.
    std::vector<win_signal*> doomed;
    capy::work_queue parked;
    std::size_t parked_work = 0;

    {
        signal_detail::signal_state* state = signal_detail::get_signal_state();
        std::lock_guard<std::mutex> state_lock(state->mutex);
        std::lock_guard<win_mutex> lock(mutex_);

        pool_.shutdown(
            [&](win_signal* impl)
            {
                acquire(impl);
                doomed.push_back(impl);
            });
        for (auto* impl : doomed)
        {
            // The parked wait's coroutine is abandoned once the locks
            // drop: its unwind can destroy the set, which takes them.
            if (std::exchange(impl->waiting_, false))
            {
                impl->pending_op_.svc = nullptr;
                parked.push(std::move(impl->pending_op_.cont));
                ++parked_work;
            }

            while (auto* reg = impl->signals_)
            {
                int const signal_number = reg->signal_number;

                // The registration table outlives every io_context, so a set
                // still registered here has to give its count and handler
                // back the way clear() would: otherwise the handler stays
                // installed for a signal no set owns any more. The per-node
                // table unlink clear() also does is skipped in favour of the
                // wholesale null-out below.
                if (state->registration_count[signal_number] == 1)
                    std::ignore = ::signal(signal_number, SIG_DFL);

                --state->registration_count[signal_number];

                impl->signals_ = reg->next_in_set;
                delete reg;
            }
        }

        // Every live registration hung off an implementation this pool
        // owns, so the whole table goes stale at once and can be dropped
        // wholesale rather than node by node. It has to be dropped:
        // deliver_signal() walks this service until the destructor
        // unlinks it from the global list.
        for (int i = 0; i < max_signal_number; ++i)
            registrations_[i] = nullptr;
    }

    for (auto* impl : doomed)
        impl->disarm_stop();

    parked.clear();

    for (std::size_t i = 0; i < parked_work; ++i)
        sched_.work_finished();

    for (auto* impl : doomed)
        release(impl);
}

inline io_object::implementation*
win_signals::construct()
{
    return pool_.acquire(*this);
}

inline void
win_signal::retire() noexcept
{
    svc_.pool_.recycle(this);
}

inline bool
is_supported_win_signal(int signal_number) noexcept
{
    switch (signal_number)
    {
    case SIGINT:
    case SIGILL:
    case SIGFPE:
    case SIGSEGV:
    case SIGTERM:
    case SIGBREAK:
    case SIGABRT:
#ifdef SIGABRT_COMPAT
    case SIGABRT_COMPAT:
#endif
        return true;
    default:
        return false;
    }
}

inline std::error_code
win_signals::add_signal(
    win_signal& impl, int signal_number, signal_set::flags_t flags)
{
    if (signal_number < 0 || signal_number >= max_signal_number ||
        !is_supported_win_signal(signal_number))
        return make_error_code(std::errc::invalid_argument);

    // Windows only supports none and dont_care flags
    constexpr auto supported = signal_set::none | signal_set::dont_care;
    if ((flags & ~supported) != signal_set::none)
        return make_error_code(std::errc::operation_not_supported);

    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> state_lock(state->mutex);
    std::lock_guard<win_mutex> lock(mutex_);

    // Check if already registered in this set
    signal_registration** insertion_point = &impl.signals_;
    signal_registration* reg              = impl.signals_;
    while (reg && reg->signal_number < signal_number)
    {
        insertion_point = &reg->next_in_set;
        reg             = reg->next_in_set;
    }

    if (reg && reg->signal_number == signal_number)
        return {}; // Already registered

    // Create new registration
    auto* new_reg          = new signal_registration;
    new_reg->signal_number = signal_number;
    new_reg->owner         = &impl;
    new_reg->undelivered   = 0;

    // Register signal handler if first registration
    if (state->registration_count[signal_number] == 0)
    {
        if (::signal(signal_number, signal_detail::corosio_signal_handler) ==
            SIG_ERR)
        {
            delete new_reg;
            return make_error_code(std::errc::invalid_argument);
        }
    }

    // Insert into set's registration list (sorted by signal number)
    new_reg->next_in_set = reg;
    *insertion_point     = new_reg;

    // Insert into service's registration table
    new_reg->next_in_table = registrations_[signal_number];
    new_reg->prev_in_table = nullptr;
    if (registrations_[signal_number])
        registrations_[signal_number]->prev_in_table = new_reg;
    registrations_[signal_number] = new_reg;

    ++state->registration_count[signal_number];

    return {};
}

inline std::error_code
win_signals::remove_signal(win_signal& impl, int signal_number)
{
    if (signal_number < 0 || signal_number >= max_signal_number)
        return make_error_code(std::errc::invalid_argument);

    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> state_lock(state->mutex);
    std::lock_guard<win_mutex> lock(mutex_);

    // Find the registration in the set
    signal_registration** deletion_point = &impl.signals_;
    signal_registration* reg             = impl.signals_;
    while (reg && reg->signal_number < signal_number)
    {
        deletion_point = &reg->next_in_set;
        reg            = reg->next_in_set;
    }

    if (!reg || reg->signal_number != signal_number)
        return {}; // Not found, no-op

    // Restore default handler if last registration
    if (state->registration_count[signal_number] == 1)
    {
        if (::signal(signal_number, SIG_DFL) == SIG_ERR)
            return make_error_code(std::errc::invalid_argument);
    }

    // Remove from set's list
    *deletion_point = reg->next_in_set;

    // Remove from service's registration table
    if (registrations_[signal_number] == reg)
        registrations_[signal_number] = reg->next_in_table;
    if (reg->prev_in_table)
        reg->prev_in_table->next_in_table = reg->next_in_table;
    if (reg->next_in_table)
        reg->next_in_table->prev_in_table = reg->prev_in_table;

    --state->registration_count[signal_number];

    delete reg;
    return {};
}

inline std::error_code
win_signals::clear_signals(win_signal& impl)
{
    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> state_lock(state->mutex);
    std::lock_guard<win_mutex> lock(mutex_);

    std::error_code first_error;

    while (signal_registration* reg = impl.signals_)
    {
        int signal_number = reg->signal_number;

        // Restore default handler if last registration
        if (state->registration_count[signal_number] == 1)
        {
            if (::signal(signal_number, SIG_DFL) == SIG_ERR && !first_error)
                first_error = make_error_code(std::errc::invalid_argument);
        }

        // Remove from set's list
        impl.signals_ = reg->next_in_set;

        // Remove from service's registration table
        if (registrations_[signal_number] == reg)
            registrations_[signal_number] = reg->next_in_table;
        if (reg->prev_in_table)
            reg->prev_in_table->next_in_table = reg->next_in_table;
        if (reg->next_in_table)
            reg->next_in_table->prev_in_table = reg->prev_in_table;

        --state->registration_count[signal_number];

        delete reg;
    }

    if (first_error)
        return first_error;
    return {};
}

inline void
win_signals::cancel_wait(win_signal& impl) noexcept
{
    bool was_waiting = false;
    signal_op* op    = nullptr;

    {
        std::lock_guard<win_mutex> lock(mutex_);
        if (impl.waiting_)
        {
            was_waiting   = true;
            impl.waiting_ = false;
            op            = &impl.pending_op_;
            sched_.cancel_posting_begin();
        }
        else
        {
            impl.cancelled_ = true;
        }
    }

    if (was_waiting)
    {
        impl.disarm_stop();
        if (op->ec_out)
            *op->ec_out = make_error_code(capy::error::canceled);
        if (op->signal_out)
            *op->signal_out = 0;
        op->d.post(std::move(op->cont));
        sched_.work_finished();
        sched_.cancel_posting_end();
    }
}

inline void
win_signals::cancel_wait_token(win_signal& impl) noexcept
{
    bool was_waiting = false;
    signal_op* op    = nullptr;

    {
        std::lock_guard<win_mutex> lock(mutex_);
        // Persist the request even when no wait is parked yet; start_wait
        // consumes this flag.
        impl.token_cancelled_ = true;
        if (impl.waiting_)
        {
            was_waiting   = true;
            impl.waiting_ = false;
            op            = &impl.pending_op_;
            sched_.cancel_posting_begin();
        }
    }

    if (was_waiting)
    {
        if (op->ec_out)
            *op->ec_out = make_error_code(capy::error::canceled);
        if (op->signal_out)
            *op->signal_out = 0;
        op->d.post(std::move(op->cont));
        sched_.work_finished();
        sched_.cancel_posting_end();
    }
}

inline void
win_signal::token_canceller::operator()() const noexcept
{
    self->svc_.cancel_wait_token(*self);
}

inline void
win_signals::start_wait(win_signal& impl, signal_op* op)
{
    bool was_cancelled = false;
    bool post_op       = false;

    {
        std::lock_guard<win_mutex> lock(mutex_);

        // Check if cancel() was called before this wait started
        if (impl.cancelled_)
        {
            was_cancelled   = true;
            impl.cancelled_ = false;
            if (op->ec_out)
                *op->ec_out = make_error_code(capy::error::canceled);
            if (op->signal_out)
                *op->signal_out = 0;
        }
        else if (impl.token_cancelled_)
        {
            // A stop request that arrived between wait() arming the callback
            // and this lock: complete now rather than parking forever. Filled
            // in under the lock and dispatched below, outside it, like the
            // cancelled_ branch above -- see the comment after this block.
            was_cancelled         = true;
            impl.token_cancelled_ = false;
            if (op->ec_out)
                *op->ec_out = make_error_code(capy::error::canceled);
            if (op->signal_out)
                *op->signal_out = 0;
        }
        else
        {
            // Check for queued signals first
            signal_registration* reg = impl.signals_;
            while (reg)
            {
                if (reg->undelivered > 0)
                {
                    --reg->undelivered;
                    op->signal_number = reg->signal_number;
                    op->svc = nullptr; // No extra work_finished needed
                    // The caller's wait() holds the handle's reference.
                    op->keep = detail::object_ref(&impl);
                    post_op  = true;
                    break;
                }
                reg = reg->next_in_set;
            }

            if (!post_op)
            {
                // No queued signals, wait for delivery
                // We call work_started() to keep io_context alive while waiting.
                // Set svc so signal_op::operator() will call work_finished().
                impl.waiting_ = true;
                op->svc       = this;
                sched_.work_started();
            }
        }
    }

    // Posted outside the lock: this runs inside the caller's own
    // suspend, so resuming it here would nest frames.
    if (was_cancelled)
    {
        impl.disarm_stop();
        op->d.post(std::move(op->cont));
    }
    else if (post_op)
    {
        impl.disarm_stop();
        post(op);
    }
}

inline void
win_signals::deliver_signal(int signal_number)
{
    if (signal_number < 0 ||
        signal_number >=
            max_signal_number) // LCOV_EXCL_LINE OS never delivers out-of-range
        return;                // LCOV_EXCL_LINE OS never delivers out-of-range

    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> lock(state->mutex);

    if (state->registration_count[signal_number] == 0)
        return;

    // Windows uses "one-shot" semantics: the handler reverts to SIG_DFL
    // after each delivery. Re-register under state->mutex while at least
    // one registration remains, so a concurrent remove()/clear() restoring
    // SIG_DFL cannot be overwritten after registration_count drops to 0.
    ::signal(signal_number, signal_detail::corosio_signal_handler);

    // Deliver to all services. We hold state->mutex while iterating, and
    // acquire each service's mutex_ inside (matching the lock order used by
    // add_signal/remove_signal) to safely read and modify registration state.
    win_signals* service = state->service_list;
    while (service)
    {
        std::lock_guard<win_mutex> svc_lock(service->mutex_);

        // Find registrations for this signal
        signal_registration* reg = service->registrations_[signal_number];
        while (reg)
        {
            win_signal* impl = reg->owner;

            if (impl->waiting_)
            {
                // Reached through the registry, not a held reference.
                // A set whose count reached zero is being destroyed,
                // and that destruction completes its wait itself.
                auto keep = detail::object_ref::try_from(impl);
                if (keep)
                {
                    impl->waiting_                  = false;
                    impl->pending_op_.signal_number = signal_number;
                    impl->pending_op_.keep          = std::move(keep);
                    service->post(&impl->pending_op_);
                }
            }
            else
            {
                // No waiter yet; increment undelivered so start_wait() will
                // find this signal immediately without blocking
                ++reg->undelivered;
            }

            reg = reg->next_in_table;
        }

        service = service->next_;
    }
}

inline void
win_signals::work_started() noexcept
{
    sched_.work_started();
}

inline void
win_signals::work_finished() noexcept
{
    sched_.work_finished();
}

inline void
win_signals::post(signal_op* op)
{
    sched_.post(op);
}

inline void
win_signals::add_service(win_signals* service)
{
    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> lock(state->mutex);

    service->next_ = state->service_list;
    service->prev_ = nullptr;
    if (state->service_list)
        state->service_list->prev_ = service;
    state->service_list = service;
}

inline void
win_signals::remove_service(win_signals* service)
{
    signal_detail::signal_state* state = signal_detail::get_signal_state();
    std::lock_guard<std::mutex> lock(state->mutex);

    if (service->next_ || service->prev_ || state->service_list == service)
    {
        if (state->service_list == service)
            state->service_list = service->next_;
        if (service->prev_)
            service->prev_->next_ = service->next_;
        if (service->next_)
            service->next_->prev_ = service->prev_;
        service->next_ = nullptr;
        service->prev_ = nullptr;
    }
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SIGNALS_HPP
