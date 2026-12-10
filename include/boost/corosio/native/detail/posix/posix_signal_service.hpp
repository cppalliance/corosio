//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_SIGNAL_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_SIGNAL_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/native/detail/posix/posix_signal.hpp>

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/capy/error.hpp>

#include <coroutine>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

/*
    POSIX Signal Service
    ====================

    Concrete signal service implementation for POSIX backends. Manages signal
    registrations via sigaction() and dispatches completions through the
    scheduler. One instance per execution_context, created on first use
    by the public signal_set.

    See the block comment further down for the full architecture overview.
*/

/*
    POSIX Signal Implementation
    ===========================

    This file implements signal handling for POSIX systems using sigaction().
    The implementation supports signal flags (SA_RESTART, etc.) and integrates
    with any POSIX-compatible scheduler via the abstract scheduler interface.

    Architecture Overview
    ---------------------

    Three layers manage signal registrations:

    1. signal_state (global singleton)
       - Tracks the global service list and per-signal registration counts
       - Stores the flags used for first registration of each signal (for
         conflict detection when multiple signal_sets register same signal)
       - Owns the mutex that protects signal handler installation/removal

    2. posix_signal_service (one per execution_context)
       - Maintains registrations_[] table indexed by signal number
       - Each slot is a doubly-linked list of signal_registrations for that signal
       - Also owns a recycling pool of all posix_signal objects it owns

    3. posix_signal (one per signal_set)
       - Owns a singly-linked list (sorted by signal number) of signal_registrations
       - Contains the pending_op_ used for wait operations

    Signal Delivery Flow
    --------------------

    Delivery uses the self-pipe trick so the signal handler itself performs
    only async-signal-safe work (mirrors Boost.Asio):

    1. Signal arrives -> corosio_posix_signal_handler(). The handler only
       write()s the signal number to the global self-pipe (write_fd) and
       restores errno. No locks, no allocation, no scheduler dispatch.

    2. The read end of the pipe is watched by one backend's event loop
       (registered via scheduler::register_signal_reader on the first
       registration). When it becomes readable the backend drains it
       (drain_signal_pipe) and calls deliver_signal() in normal context.

    3. deliver_signal() iterates all posix_signal_service services:
       - If a signal_set is waiting (impl->waiting_ == true), post the signal_op
         to the scheduler for immediate completion
       - Otherwise, increment reg->undelivered to queue the signal

    4. When wait() is called via start_wait():
       - First check for queued signals (undelivered > 0); if found, post
         immediate completion without blocking
       - Otherwise, set waiting_ = true and call work_started() to keep
         the io_context alive

    Locking Protocol
    ----------------

    Two mutex levels exist (MUST acquire in this order to avoid deadlock):
      1. signal_state::mutex - protects handler registration and service list
      2. posix_signal_service::mutex_ - protects per-service registration tables

    Async-Signal-Safety
    -------------------

    The C signal handler (corosio_posix_signal_handler) performs only
    async-signal-safe operations: it reads the single global write_fd and
    calls write(), saving/restoring errno. It never locks a mutex, allocates
    memory, or dispatches through the scheduler. All of that happens in
    deliver_signal(), which runs in normal thread context from the backend
    event loop after draining the self-pipe. There is therefore no
    self-deadlock risk if a signal arrives while a thread holds state->mutex
    or service->mutex_.

    Flag Handling
    -------------

    - Flags are abstract values in the public API (signal_set::flags_t)
    - flags_supported() validates that requested flags are available on
      this platform; returns false if SA_NOCLDWAIT is unavailable and
      no_child_wait is requested
    - to_sigaction_flags() maps validated flags to actual SA_* constants
    - First registration of a signal establishes the flags; subsequent
      registrations must be compatible (same flags or dont_care)
    - Requesting unavailable flags returns operation_not_supported

    Work Tracking
    -------------

    When waiting for a signal:
      - start_wait() calls sched_->work_started() to prevent io_context::run()
        from returning while we wait
      - signal_op::svc is set to point to the service
      - signal_op::operator()() calls work_finished() after resuming the coroutine

    If a signal was already queued (undelivered > 0), no work tracking is needed
    because completion is posted immediately.
*/

namespace boost::corosio {

namespace detail {

/** Signal service for POSIX backends.

    Manages signal registrations via sigaction() and dispatches signal
    completions through the scheduler. One instance per execution_context.
*/
class BOOST_COROSIO_DECL posix_signal_service final
    : public capy::execution_context::service
    , public io_object::io_service
{
    friend class posix_signal;

public:
    using key_type = posix_signal_service;

    explicit posix_signal_service(capy::execution_context& ctx);
    ~posix_signal_service() override;

    posix_signal_service(posix_signal_service const&)            = delete;
    posix_signal_service& operator=(posix_signal_service const&) = delete;

    io_object::implementation* construct() override;

    void destroy(io_object::implementation* p) override
    {
        auto& impl              = static_cast<posix_signal&>(*p);
        [[maybe_unused]] auto n = impl.clear();
        impl.disarm_stop();
        impl.cancel();
        release(&impl);
    }

    /** Shut down the service.

        Gives every registration its live implementations still hold
        back to the process-global table. The implementations are
        freed when their handles release them, or when the service is
        destroyed if a handle outlives it.
    */
    void shutdown() override;

    std::error_code add_signal(
        posix_signal& impl, int signal_number, signal_set::flags_t flags);

    std::error_code remove_signal(posix_signal& impl, int signal_number);

    std::error_code clear_signals(posix_signal& impl);

    void cancel_wait(posix_signal& impl) noexcept;
    void start_wait(posix_signal& impl, signal_op* op);

    /** Cancel an in-flight wait on behalf of a stop token.

        Like @ref cancel_wait, but it records the request for a wait not
        yet parked and leaves the stop callback armed: it runs inside
        that callback, whose destructor would wait for it.
    */
    void cancel_wait_token(posix_signal& impl) noexcept;

    /** Clear the per-operation stop flag before a new wait arms.

        Lives here rather than on the implementation because `mutex_` is
        the service's; the service is a friend of `posix_signal`, not the
        reverse.
    */
    void reset_token_cancel(posix_signal& impl) noexcept
    {
        std::lock_guard lock(mutex_);
        impl.token_cancelled_ = false;
    }

    static void deliver_signal(int signal_number);

    void work_started() noexcept;
    void work_finished() noexcept;
    void post(signal_op* op);

private:
    static void add_service(posix_signal_service* service);
    static void remove_service(posix_signal_service* service);

    scheduler* sched_;
    std::mutex mutex_;

    // Registers the signal self-pipe's read end with sched_ exactly once per
    // service, so every io_context that waits on a signal can drain the pipe.
    // A once_flag (not a bool under mutex_) because registration must run
    // without holding mutex_ or the signal-state mutex — see add_signal.
    std::mutex reader_mutex_;
    bool reader_registered_ = false;

    object_pool<posix_signal> pool_;

    // Per-signal registration table
    signal_registration* registrations_[max_signal_number];

    // Registration counts for each signal
    std::size_t registration_count_[max_signal_number];

    // Linked list of all posix_signal_service services for signal delivery
    posix_signal_service* next_ = nullptr;
    posix_signal_service* prev_ = nullptr;
};

} // namespace detail

} // namespace boost::corosio

// ---------------------------------------------------------------------------
// Inline implementation
// ---------------------------------------------------------------------------

namespace boost::corosio {

namespace detail {

namespace posix_signal_detail {

struct signal_state
{
    std::mutex mutex;
    posix_signal_service* service_list                      = nullptr;
    std::size_t registration_count[max_signal_number]       = {};
    signal_set::flags_t registered_flags[max_signal_number] = {};

    // Self-pipe used to defer signal delivery out of handler context.
    // The C handler writes the signal number to write_fd (async-signal-
    // safe); a backend event loop drains read_fd and calls deliver_signal()
    // in normal context. Created once (on the first signal registration) and
    // kept for the process lifetime. Each posix_signal_service registers the
    // read end with its own scheduler (see reader_once_) so every running
    // io_context can drain it; multiple readers on one pipe are safe because
    // each signal is a fixed sizeof(int) record read atomically.
    int read_fd  = -1;
    int write_fd = -1;
};

BOOST_COROSIO_DECL signal_state* get_signal_state();

// Check if requested flags are supported on this platform.
// Returns true if all flags are supported, false otherwise.
inline bool
flags_supported([[maybe_unused]] signal_set::flags_t flags)
{
#ifndef SA_NOCLDWAIT
    if (flags & signal_set::no_child_wait)
        return false;
#endif
    return true;
}

// Map abstract flags to sigaction() flags.
// Caller must ensure flags_supported() returns true first.
inline int
to_sigaction_flags(signal_set::flags_t flags)
{
    int sa_flags = 0;
    if (flags & signal_set::restart)
        sa_flags |= SA_RESTART;
    if (flags & signal_set::no_child_stop)
        sa_flags |= SA_NOCLDSTOP;
#ifdef SA_NOCLDWAIT
    if (flags & signal_set::no_child_wait)
        sa_flags |= SA_NOCLDWAIT;
#endif
    if (flags & signal_set::no_defer)
        sa_flags |= SA_NODEFER;
    if (flags & signal_set::reset_handler)
        sa_flags |= SA_RESETHAND;
    return sa_flags;
}

// Check if two flag values are compatible
inline bool
flags_compatible(signal_set::flags_t existing, signal_set::flags_t requested)
{
    // dont_care is always compatible
    if ((existing & signal_set::dont_care) ||
        (requested & signal_set::dont_care))
        return true;

    // Mask out dont_care bit for comparison
    constexpr auto mask = ~signal_set::dont_care;
    return (existing & mask) == (requested & mask);
}

// Lazily create the global signal self-pipe. Idempotent; call under
// state->mutex before installing the first signal handler so write_fd is
// valid by the time the handler can fire. Both ends are non-blocking and
// close-on-exec (mirrors the reactor self-pipe setup in select_scheduler).
// Returns the failing call's errno and leaves the fds at -1 if creation
// fails: an exhausted descriptor table and a rejected fcntl are different
// problems to the caller of add().
inline int
make_signal_pipe(int (&fds)[2]) noexcept
{
#if BOOST_COROSIO_HAS_ATOMIC_CLOEXEC
    if (::pipe2(fds, O_CLOEXEC) < 0)
#else
    if (::pipe(fds) < 0)
#endif
        return errno;

    for (int i = 0; i < 2; ++i)
    {
        int fl = ::fcntl(fds[i], F_GETFL, 0);
        if (fl == -1 || ::fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) == -1 ||
            ::fcntl(fds[i], F_SETFD, FD_CLOEXEC) == -1)
        {
            int const err = errno;
            ::close(fds[0]);
            ::close(fds[1]);
            return err;
        }
    }
    return 0;
}

// A forked child inherits the handler and both pipe ends, so a signal
// sent to the child would be written into the pipe the parent drains,
// and the parent would report a signal it never received. Give the
// child a pipe of its own, moved onto the inherited descriptor numbers
// so nothing in the child is left holding a closed descriptor. Runs in
// the child, where only this thread exists, so state->mutex is not
// taken (another thread may have held it at the fork); every call here
// is async-signal-safe.
extern "C" inline void
signal_pipe_after_fork_child()
{
    signal_state* state = get_signal_state();
    if (state->write_fd < 0)
        return;
    int fds[2];
    if (make_signal_pipe(fds) != 0)
    {
        if (state->read_fd >= 0)
            ::close(state->read_fd);
        ::close(state->write_fd);
        state->read_fd  = -1;
        state->write_fd = -1;
        return;
    }
    // dup2 clears close-on-exec; O_NONBLOCK lives on the pipe itself.
    if (::dup2(fds[1], state->write_fd) >= 0)
        ::fcntl(state->write_fd, F_SETFD, FD_CLOEXEC);
    else
    {
        ::close(state->write_fd);
        state->write_fd = -1;
    }
    ::close(fds[1]);
    if (state->read_fd < 0)
        state->read_fd = fds[0];
    else
    {
        if (::dup2(fds[0], state->read_fd) >= 0)
            ::fcntl(state->read_fd, F_SETFD, FD_CLOEXEC);
        ::close(fds[0]);
    }
}

[[nodiscard]] inline std::error_code
open_signal_pipe(signal_state* state)
{
    if (state->read_fd >= 0)
        return {};

    int fds[2];
    if (int err = make_signal_pipe(fds))
        return make_err(err);

    static bool const fork_handler =
        ::pthread_atfork(nullptr, nullptr, &signal_pipe_after_fork_child) == 0;
    std::ignore = fork_handler;

    state->read_fd  = fds[0];
    state->write_fd = fds[1];
    return {};
}

// C signal handler. Async-signal-safe: it touches only the single global
// write_fd (an int set before any handler is installed) and calls write(),
// which POSIX lists as async-signal-safe. errno is saved and restored so an
// interrupted foreground syscall is unaffected. A full pipe (write returns
// EAGAIN) or a short write is intentionally dropped — the reactor still
// coalesces because deliver_signal reports the signal to every waiting set.
inline void
corosio_posix_signal_handler(int signal_number)
{
    int saved_errno     = errno;
    signal_state* state = get_signal_state();
    [[maybe_unused]] ssize_t r =
        ::write(state->write_fd, &signal_number, sizeof(int));
    errno = saved_errno;
    // With sigaction(), the handler persists automatically (unlike some
    // signal() implementations that reset to SIG_DFL).
}

// Drain the signal self-pipe and deliver each pending signal. Runs in normal
// thread context from the backend event loop, so deliver_signal()'s mutex
// locking and scheduler post are safe here. Reads until EAGAIN (edge-
// triggered backends require a full drain per readiness event).
inline void
drain_signal_pipe()
{
    signal_state* state = get_signal_state();
    int signal_number;
    for (;;)
    {
        ssize_t n = ::read(state->read_fd, &signal_number, sizeof(int));
        if (n == static_cast<ssize_t>(sizeof(int)))
        {
            posix_signal_service::deliver_signal(signal_number);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
}

} // namespace posix_signal_detail

// signal_op implementation

inline void
signal_op::operator()() noexcept
{
    if (ec_out)
        *ec_out = {};
    if (signal_out)
        *signal_out = signal_number;

    // Copied out before the reference drops: this op is embedded in
    // the set, which the release may recycle.
    auto* service = svc;
    svc           = nullptr;
    auto c        = std::move(cont);
    auto ex       = d;
    auto k        = std::move(keep);

    if (k)
        static_cast<posix_signal*>(k.get())->disarm_stop();

    // A throw terminates: the wait is no longer parked, so nothing else
    // could resume or abandon the coroutine.
    ex.post(std::move(c));

    // Balance the work_started() from start_wait
    if (service)
        service->work_finished();
}

inline void
signal_op::destroy()
{
    // Embedded in posix_signal: copy out before releasing keep or
    // unwinding the coroutine (which may own the set).
    auto* service = std::exchange(svc, nullptr);
    auto c        = std::move(cont);
    auto k        = std::move(keep);
    if (k)
        static_cast<posix_signal*>(k.get())->disarm_stop();
    c.reset();
    if (service)
        service->work_finished();
}

// posix_signal implementation

inline posix_signal::posix_signal(posix_signal_service& svc) noexcept
    : svc_(svc)
{
}

inline std::coroutine_handle<>
posix_signal::wait(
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
    // concurrently running callback returns, and that callback takes
    // posix_signal_service::mutex_.
    disarm_stop();

    if (token.stop_requested())
    {
        if (ec)
            *ec = make_error_code(capy::error::canceled);
        if (signal_out)
            *signal_out = 0;
        d.post(std::move(pending_op_.cont));
        // completion is always posted to scheduler queue, never inline.
        return std::noop_coroutine();
    }

    // Clearing the flag before arming is load-bearing: reset_token_cancel
    // must run immediately before emplace, not before the early return
    // above.
    svc_.reset_token_cancel(*this);
    if (token.stop_possible())
        arm_stop(token);

    svc_.start_wait(*this, &pending_op_);
    // completion is always posted to scheduler queue, never inline.
    return std::noop_coroutine();
}

inline std::error_code
posix_signal::add(int signal_number, signal_set::flags_t flags)
{
    return svc_.add_signal(*this, signal_number, flags);
}

inline std::error_code
posix_signal::remove(int signal_number)
{
    return svc_.remove_signal(*this, signal_number);
}

inline std::error_code
posix_signal::clear()
{
    return svc_.clear_signals(*this);
}

inline void
posix_signal::cancel() noexcept
{
    svc_.cancel_wait(*this);
}

// posix_signal_service implementation

inline posix_signal_service::posix_signal_service(
    capy::execution_context& ctx)
    : sched_(&get_scheduler(ctx))
{
    for (int i = 0; i < max_signal_number; ++i)
    {
        registrations_[i]      = nullptr;
        registration_count_[i] = 0;
    }
    add_service(this);
}

inline posix_signal_service::~posix_signal_service()
{
    remove_service(this);
}

inline void
posix_signal_service::shutdown()
{
    // Each visited impl is pinned with acquire() so a handle
    // destroy() racing this walk cannot free it mid-walk. The
    // matching release() runs after the locks drop: if that handle's
    // destroy() raced in, this release() is the last one, and
    // ~posix_signal destroys an armed stop_cb_ whose ~stop_callback
    // waits on a token_canceller that takes mutex_.
    std::vector<posix_signal*> doomed;
    capy::work_queue parked;
    std::size_t parked_work = 0;

    {
        posix_signal_detail::signal_state* state =
            posix_signal_detail::get_signal_state();
        std::lock_guard state_lock(state->mutex);
        std::lock_guard lock(mutex_);

        pool_.shutdown(
            [&](posix_signal* impl)
            {
                acquire(impl);
                doomed.push_back(impl);
            });
        for (auto* impl : doomed)
        {
            // The parked wait's coroutine is destroyed once the locks
            // drop: destroying it can destroy the set, which takes them.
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
                // still registered here has to give its count and disposition
                // back the way clear() would: otherwise the signal stays
                // installed with these flags and the next add() of it is
                // refused. The per-node table unlink clear() also does is
                // skipped in favour of the wholesale null-out below.
                if (state->registration_count[signal_number] == 1)
                {
                    struct sigaction sa = {};
                    sa.sa_handler       = SIG_DFL;
                    sigemptyset(&sa.sa_mask);
                    sa.sa_flags = 0;
                    std::ignore = ::sigaction(signal_number, &sa, nullptr);
                    state->registered_flags[signal_number] = signal_set::none;
                }

                --state->registration_count[signal_number];
                --registration_count_[signal_number];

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
        sched_->work_finished();

    for (auto* impl : doomed)
        release(impl);
}

inline io_object::implementation*
posix_signal_service::construct()
{
    return pool_.acquire(*this);
}

inline void
posix_signal::retire() noexcept
{
    svc_.pool_.recycle(this);
}

inline std::error_code
posix_signal_service::add_signal(
    posix_signal& impl, int signal_number, signal_set::flags_t flags)
{
    if (signal_number < 0 || signal_number >= max_signal_number)
        return make_error_code(std::errc::invalid_argument);

    // Validate that requested flags are supported on this platform
    // (e.g., SA_NOCLDWAIT may not be available on all POSIX systems)
    if (!posix_signal_detail::flags_supported(flags))
        return make_error_code(std::errc::operation_not_supported);

    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();

    // Ensure the global self-pipe exists and this service's scheduler is
    // watching its read end, BEFORE taking the registration locks:
    // register_signal_reader takes the descriptor mutex (via
    // register_descriptor), which no path may take while holding the
    // signal-state or service mutexes. call_once makes the once-per-service
    // registration safe when two signal_sets on this context race add()
    // from different threads.
    {
        std::lock_guard state_lock(state->mutex);
        if (auto ec = posix_signal_detail::open_signal_pipe(state))
            return ec;
    }
    {
        // Success-latched so a failed environmental registration
        // (epoll_ctl ENOMEM/ENOSPC) is retried by the next add()
        // instead of being lost; the code travels the return channel.
        std::lock_guard reg_lock(reader_mutex_);
        if (!reader_registered_)
        {
            if (auto ec = sched_->register_signal_reader(state->read_fd))
                return ec;
            reader_registered_ = true;
        }
    }

    std::lock_guard state_lock(state->mutex);
    std::lock_guard lock(mutex_);

    // Find insertion point (list is sorted by signal number)
    signal_registration** insertion_point = &impl.signals_;
    signal_registration* reg              = impl.signals_;
    while (reg && reg->signal_number < signal_number)
    {
        insertion_point = &reg->next_in_set;
        reg             = reg->next_in_set;
    }

    // Already registered in this set - check flag compatibility
    // (same signal_set adding same signal twice with different flags)
    if (reg && reg->signal_number == signal_number)
    {
        if (!posix_signal_detail::flags_compatible(reg->flags, flags) ||
            !posix_signal_detail::flags_compatible(
                state->registered_flags[signal_number], flags))
            return make_error_code(std::errc::invalid_argument);
        if ((state->registered_flags[signal_number] & signal_set::dont_care) &&
            !(flags & signal_set::dont_care))
        {
            struct sigaction sa = {};
            sa.sa_handler       = posix_signal_detail::corosio_posix_signal_handler;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = posix_signal_detail::to_sigaction_flags(flags);
            if (::sigaction(signal_number, &sa, nullptr) < 0)
                return make_error_code(std::errc::invalid_argument);
            state->registered_flags[signal_number] = flags;
        }
        if ((reg->flags & signal_set::dont_care) &&
            !(flags & signal_set::dont_care))
            reg->flags = flags;
        return {};
    }

    // Check flag compatibility with global registration
    // (different signal_set already registered this signal with different flags)
    if (state->registration_count[signal_number] > 0)
    {
        if (!posix_signal_detail::flags_compatible(
                state->registered_flags[signal_number], flags))
            return make_error_code(std::errc::invalid_argument);
    }

    auto* new_reg          = new signal_registration;
    new_reg->signal_number = signal_number;
    new_reg->flags         = flags;
    new_reg->owner         = &impl;
    new_reg->undelivered   = 0;

    // Install signal handler on first global registration, or upgrade
    // from dont_care when concrete flags are requested.
    bool const install_handler =
        state->registration_count[signal_number] == 0 ||
        ((state->registered_flags[signal_number] & signal_set::dont_care) &&
         !(flags & signal_set::dont_care));
    if (install_handler)
    {
        struct sigaction sa = {};
        sa.sa_handler       = posix_signal_detail::corosio_posix_signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = posix_signal_detail::to_sigaction_flags(flags);

        if (::sigaction(signal_number, &sa, nullptr) < 0)
        {
            delete new_reg;
            return make_error_code(std::errc::invalid_argument);
        }

        // Store the concrete (or initial dont_care) flags.
        state->registered_flags[signal_number] = flags;
    }

    new_reg->next_in_set = reg;
    *insertion_point     = new_reg;

    new_reg->next_in_table = registrations_[signal_number];
    new_reg->prev_in_table = nullptr;
    if (registrations_[signal_number])
        registrations_[signal_number]->prev_in_table = new_reg;
    registrations_[signal_number] = new_reg;

    ++state->registration_count[signal_number];
    ++registration_count_[signal_number];

    return {};
}

inline std::error_code
posix_signal_service::remove_signal(posix_signal& impl, int signal_number)
{
    if (signal_number < 0 || signal_number >= max_signal_number)
        return make_error_code(std::errc::invalid_argument);

    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();
    std::lock_guard state_lock(state->mutex);
    std::lock_guard lock(mutex_);

    signal_registration** deletion_point = &impl.signals_;
    signal_registration* reg             = impl.signals_;
    while (reg && reg->signal_number < signal_number)
    {
        deletion_point = &reg->next_in_set;
        reg            = reg->next_in_set;
    }

    if (!reg || reg->signal_number != signal_number)
        return {};

    // Restore default handler on last global unregistration
    if (state->registration_count[signal_number] == 1)
    {
        struct sigaction sa = {};
        sa.sa_handler       = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;

        if (::sigaction(signal_number, &sa, nullptr) < 0)
            return make_error_code(std::errc::invalid_argument);

        // Clear stored flags
        state->registered_flags[signal_number] = signal_set::none;
    }

    *deletion_point = reg->next_in_set;

    if (registrations_[signal_number] == reg)
        registrations_[signal_number] = reg->next_in_table;
    if (reg->prev_in_table)
        reg->prev_in_table->next_in_table = reg->next_in_table;
    if (reg->next_in_table)
        reg->next_in_table->prev_in_table = reg->prev_in_table;

    --state->registration_count[signal_number];
    --registration_count_[signal_number];

    delete reg;
    return {};
}

inline std::error_code
posix_signal_service::clear_signals(posix_signal& impl)
{
    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();
    std::lock_guard state_lock(state->mutex);
    std::lock_guard lock(mutex_);

    std::error_code first_error;

    while (signal_registration* reg = impl.signals_)
    {
        int signal_number = reg->signal_number;

        if (state->registration_count[signal_number] == 1)
        {
            struct sigaction sa = {};
            sa.sa_handler       = SIG_DFL;
            sigemptyset(&sa.sa_mask);
            sa.sa_flags = 0;

            if (::sigaction(signal_number, &sa, nullptr) < 0 && !first_error)
                first_error = make_error_code(std::errc::invalid_argument);

            // Clear stored flags
            state->registered_flags[signal_number] = signal_set::none;
        }

        impl.signals_ = reg->next_in_set;

        if (registrations_[signal_number] == reg)
            registrations_[signal_number] = reg->next_in_table;
        if (reg->prev_in_table)
            reg->prev_in_table->next_in_table = reg->next_in_table;
        if (reg->next_in_table)
            reg->next_in_table->prev_in_table = reg->prev_in_table;

        --state->registration_count[signal_number];
        --registration_count_[signal_number];

        delete reg;
    }

    if (first_error)
        return first_error;
    return {};
}

inline void
posix_signal_service::cancel_wait(posix_signal& impl) noexcept
{
    bool was_waiting = false;
    signal_op* op    = nullptr;

    {
        std::lock_guard lock(mutex_);
        if (impl.waiting_)
        {
            was_waiting   = true;
            impl.waiting_ = false;
            op            = &impl.pending_op_;
            sched_->cancel_posting_begin();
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
        sched_->work_finished();
        sched_->cancel_posting_end();
    }
}

inline void
posix_signal_service::cancel_wait_token(posix_signal& impl) noexcept
{
    bool was_waiting = false;
    signal_op* op    = nullptr;

    {
        std::lock_guard lock(mutex_);
        // Persist the request even when no wait is parked yet: wait()
        // arms the callback before start_wait takes this lock, and
        // start_wait consumes this flag.
        impl.token_cancelled_ = true;
        if (impl.waiting_)
        {
            was_waiting   = true;
            impl.waiting_ = false;
            op            = &impl.pending_op_;
            sched_->cancel_posting_begin();
        }
    }

    if (was_waiting)
    {
        if (op->ec_out)
            *op->ec_out = make_error_code(capy::error::canceled);
        if (op->signal_out)
            *op->signal_out = 0;
        op->d.post(std::move(op->cont));
        sched_->work_finished();
        sched_->cancel_posting_end();
    }
}

inline void
posix_signal::token_canceller::operator()() const noexcept
{
    self->svc_.cancel_wait_token(*self);
}

inline void
posix_signal_service::start_wait(posix_signal& impl, signal_op* op)
{
    bool was_cancelled = false;
    bool post_op       = false;

    {
        std::lock_guard lock(mutex_);

        if (impl.token_cancelled_)
        {
            // A stop request that arrived between wait() arming the callback
            // and this lock: complete now rather than parking forever.
            impl.token_cancelled_ = false;
            was_cancelled         = true;
            if (op->ec_out)
                *op->ec_out = make_error_code(capy::error::canceled);
            if (op->signal_out)
                *op->signal_out = 0;
        }
        else
        {
            // Check for queued signals first (signal arrived before wait started)
            signal_registration* reg = impl.signals_;
            while (reg)
            {
                if (reg->undelivered > 0)
                {
                    --reg->undelivered;
                    op->signal_number = reg->signal_number;
                    // svc=nullptr: no work_finished needed since we never called work_started
                    op->svc = nullptr;
                    // The caller's wait() holds the handle's reference.
                    op->keep = detail::object_ref(&impl);
                    post_op  = true;
                    break;
                }
                reg = reg->next_in_set;
            }

            if (!post_op)
            {
                // No queued signals - wait for delivery
                impl.waiting_ = true;
                // svc=this: signal_op::operator() will call work_finished() to balance this
                op->svc = this;
                sched_->work_started();
            }
        }
    }

    if (was_cancelled)
    {
        impl.disarm_stop();
        op->d.post(std::move(op->cont));
    }
    else if (post_op)
    {
        impl.disarm_stop();
        sched_->post(op);
    }
}

inline void
posix_signal_service::deliver_signal(int signal_number)
{
    if (signal_number < 0 || signal_number >= max_signal_number)
        return;

    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();
    std::lock_guard lock(state->mutex);

    posix_signal_service* service = state->service_list;
    while (service)
    {
        std::lock_guard svc_lock(service->mutex_);

        signal_registration* reg = service->registrations_[signal_number];
        while (reg)
        {
            posix_signal* impl = static_cast<posix_signal*>(reg->owner);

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
                ++reg->undelivered;
            }

            reg = reg->next_in_table;
        }

        service = service->next_;
    }
}

inline void
posix_signal_service::work_started() noexcept
{
    sched_->work_started();
}

inline void
posix_signal_service::work_finished() noexcept
{
    sched_->work_finished();
}

inline void
posix_signal_service::post(signal_op* op)
{
    sched_->post(op);
}

inline void
posix_signal_service::add_service(posix_signal_service* service)
{
    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();
    std::lock_guard lock(state->mutex);

    service->next_ = state->service_list;
    service->prev_ = nullptr;
    if (state->service_list)
        state->service_list->prev_ = service;
    state->service_list = service;
}

inline void
posix_signal_service::remove_service(posix_signal_service* service)
{
    posix_signal_detail::signal_state* state =
        posix_signal_detail::get_signal_state();
    std::lock_guard lock(state->mutex);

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

} // namespace detail
} // namespace boost::corosio

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_SIGNAL_SERVICE_HPP
