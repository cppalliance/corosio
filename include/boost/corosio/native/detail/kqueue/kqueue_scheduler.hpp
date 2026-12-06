//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_KQUEUE_KQUEUE_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_KQUEUE_KQUEUE_SCHEDULER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_KQUEUE

#include <boost/corosio/detail/config.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/corosio/native/detail/reactor/reactor_signal_pipe.hpp>

#include <boost/corosio/native/detail/kqueue/kqueue_traits.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/make_err.hpp>

#include <boost/corosio/detail/except.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <tuple>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

namespace boost::corosio::detail {

struct kqueue_op;

/* Every call on a kqueue goes through kqueue_call, because Darwin
   needs kevent64 for one case: a poll with a zero timeout that finds
   nothing ready. kevent with a zero timespec takes ~12us there; only
   KEVENT_FLAG_IMMEDIATE returns at once. A kqueue accepts a single
   flavor of call, so the registrations use kevent64 as well.
*/
#if defined(__APPLE__)
using kqueue_event = struct kevent64_s;
#else
using kqueue_event = struct kevent;
#endif

/// Fill @p ev, as EV_SET does.
inline void
kqueue_set(
    kqueue_event& ev,
    int ident,
    short filter,
    unsigned short flags,
    unsigned fflags,
    void* udata) noexcept
{
#if defined(__APPLE__)
    EV_SET64(
        &ev, static_cast<std::uint64_t>(ident), filter, flags, fflags, 0,
        reinterpret_cast<std::uint64_t>(udata), 0, 0);
#else
    EV_SET(&ev, static_cast<uintptr_t>(ident), filter, flags, fflags, 0, udata);
#endif
}

/// The udata stored by kqueue_set.
inline void*
kqueue_udata(kqueue_event const& ev) noexcept
{
#if defined(__APPLE__)
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(ev.udata));
#else
    return ev.udata;
#endif
}

/// Call kevent on @p kq; a zero @p ts polls without waiting.
inline int
kqueue_call(
    int kq,
    kqueue_event const* changes,
    int nchanges,
    kqueue_event* events,
    int nevents,
    struct timespec const* ts) noexcept
{
#if defined(__APPLE__)
    unsigned flags = 0;
    if (ts && ts->tv_sec == 0 && ts->tv_nsec == 0)
    {
        flags = KEVENT_FLAG_IMMEDIATE;
        ts    = nullptr;
    }
    return ::kevent64(kq, changes, nchanges, events, nevents, flags, ts);
#else
    return ::kevent(kq, changes, nchanges, events, nevents, ts);
#endif
}

/** macOS/BSD scheduler using kqueue for I/O multiplexing.

    This scheduler implements the scheduler interface using the BSD kqueue
    API for efficient I/O event notification. It uses a single reactor model
    where one thread runs kevent() while other threads
    wait on a condition variable for handler work. This design provides:

    - Handler parallelism: N posted handlers can execute on N threads
    - No thundering herd: condition_variable wakes exactly one thread
    - IOCP parity: Behavior matches Windows I/O completion port semantics

    When threads call run(), they first try to execute queued handlers.
    If the queue is empty and no reactor is running, one thread becomes
    the reactor and runs kevent(). Other threads wait on a condition
    variable until handlers are available.

    kqueue uses EV_CLEAR for edge-triggered semantics (equivalent to
    epoll's EPOLLET). A descriptor gets EVFILT_READ at registration and
    EVFILT_WRITE when a write-direction operation first parks, as asio
    does; both stay registered until the descriptor is closed.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL kqueue_scheduler final : public reactor_scheduler
{
public:
    /** Construct the scheduler.

        Creates a kqueue file descriptor via kqueue(), sets
        close-on-exec, and registers EVFILT_USER for reactor
        interruption. On failure the kqueue fd is closed before
        throwing.

        @param ctx Reference to the owning execution_context.
        @param concurrency_hint Hint for expected thread count (unused).

        @throws std::system_error if kqueue() fails, if setting
            FD_CLOEXEC on the kqueue fd fails, or if registering
            the EVFILT_USER event fails. The error code contains
            the errno from the failed syscall.
    */
    kqueue_scheduler(capy::execution_context& ctx, int concurrency_hint = -1);

    /** Destructor.

        Closes the kqueue file descriptor if valid. Does not throw.
    */
    ~kqueue_scheduler();

    kqueue_scheduler(kqueue_scheduler const&)            = delete;
    kqueue_scheduler& operator=(kqueue_scheduler const&) = delete;

    /// Shut down the scheduler, draining pending operations.
    void shutdown() override;

    /// Apply runtime configuration, resizing the event buffer.
    void configure_reactor(
        unsigned max_events,
        unsigned budget_init,
        unsigned budget_max,
        unsigned unassisted) override;

    /** Return the kqueue file descriptor.

        Used by socket services to register file descriptors
        for I/O event notification.

        @return The kqueue file descriptor.
    */
    int kq_fd() const noexcept
    {
        return kq_fd_;
    }

    /** Register a descriptor for persistent monitoring.

        Adds EVFILT_READ (EV_CLEAR) for @a fd and stores @a desc in the
        kevent udata field so that the reactor can dispatch events to
        the correct reactor_descriptor_state. EVFILT_WRITE is added later
        by ensure_write_registered.

        @param fd The file descriptor to register.
        @param desc Pointer to the caller-owned reactor_descriptor_state.

        @return The error if kevent(EV_ADD) fails, otherwise a default
        constructed error code.
    */
    std::error_code
    register_descriptor(int fd, reactor_descriptor_state* desc) const;

    /** Add EVFILT_WRITE for @a fd if it is not registered yet.

        Called with `desc->mutex` held, when a write-direction
        operation is about to park.

        @param fd The registered file descriptor.
        @param desc Its reactor_descriptor_state.

        @return The kernel's refusal of the filter, otherwise a default
        constructed error code.
    */
    std::error_code ensure_write_registered(
        int fd, reactor_descriptor_state* desc) const noexcept;

    /** Deregister a persistently registered descriptor.

        Issues kevent(EV_DELETE) for both EVFILT_READ and EVFILT_WRITE.
        Errors are silently ignored because the fd may already be
        closed and kqueue automatically removes closed descriptors.

        @param fd The file descriptor to deregister.
    */
    void deregister_descriptor(int fd) const;

    /// Watch the read end of the POSIX signal self-pipe (see scheduler.hpp).
    [[nodiscard]] std::error_code register_signal_reader(int read_fd) override
    {
        return register_descriptor(read_fd, signal_pipe_reader_.arm());
    }

private:
    void run_task(lock_type& lock, context_type& ctx, long timeout_us) override;
    void interrupt_reactor() const override;
    long calculate_timeout(long requested_timeout_us) const;

    int kq_fd_;

    // Watches the global signal self-pipe's read end (armed lazily by
    // register_signal_reader on the first signal registration).
    reactor_signal_pipe_reader signal_pipe_reader_;

    // EVFILT_USER idempotency
    mutable std::atomic<bool> user_event_armed_{false};

    // Event buffer sized from max_events_per_poll_.
    std::vector<kqueue_event> event_buffer_;
};

inline kqueue_scheduler::kqueue_scheduler(capy::execution_context&, int)
    : kq_fd_(-1)
    , event_buffer_(max_events_per_poll_)
{
    kq_fd_ = ::kqueue();
    if (kq_fd_ < 0)
        detail::throw_system_error(make_err(errno), "kqueue");

    if (::fcntl(kq_fd_, F_SETFD, FD_CLOEXEC) == -1)
    {
        int errn = errno;
        ::close(kq_fd_);
        detail::throw_system_error(make_err(errn), "fcntl (kqueue FD_CLOEXEC)");
    }

    kqueue_event ev;
    kqueue_set(ev, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, nullptr);
    if (kqueue_call(kq_fd_, &ev, 1, nullptr, 0, nullptr) < 0)
    {
        int errn = errno;
        ::close(kq_fd_);
        detail::throw_system_error(make_err(errn), "kevent (EVFILT_USER)");
    }

    completed_ops_.push(&task_op_);
}

inline kqueue_scheduler::~kqueue_scheduler()
{
    if (kq_fd_ >= 0)
        ::close(kq_fd_);
}

inline void
kqueue_scheduler::shutdown()
{
    shutdown_drain();

    if (kq_fd_ >= 0)
        interrupt_reactor();
}

inline void
kqueue_scheduler::configure_reactor(
    unsigned max_events,
    unsigned budget_init,
    unsigned budget_max,
    unsigned unassisted)
{
    reactor_scheduler::configure_reactor(
        max_events, budget_init, budget_max, unassisted);
    event_buffer_.resize(max_events_per_poll_);
}

/// Add one edge-triggered filter for @p fd; returns 0 or the errno.
inline int
kqueue_add_filter(int kq, int fd, short filter, void* udata) noexcept
{
    kqueue_event ch;
    kqueue_set(ch, fd, filter, EV_ADD | EV_CLEAR | EV_RECEIPT, 0, udata);
    kqueue_event receipt;
    int r;
    do
    {
        r = kqueue_call(kq, &ch, 1, &receipt, 1, nullptr);
    }
    while (r < 0 && errno == EINTR);
    if (r < 0)
        return errno;
    return (receipt.flags & EV_ERROR) ? static_cast<int>(receipt.data) : 0;
}

inline std::error_code
kqueue_scheduler::register_descriptor(
    int fd, reactor_descriptor_state* desc) const
{
    // Initialized before the add: another run thread's reactor can
    // dispatch an event for the descriptor as soon as it is added.
    // A completion queued by an earlier registration of the same state
    // may still be running, so the fields it reads change under its
    // mutex, and the mutex mode is only written when it differs.
    if (desc->mutex.enabled() != reactor_io_locking_)
        desc->mutex.set_enabled(reactor_io_locking_);
    {
        conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
        desc->registered_events = reactor_event_read;
        desc->unpollable        = false;
        desc->fd                = fd;
        desc->scheduler_        = this;
        desc->ready_events_.store(0, std::memory_order_release);
        // object_ref_ is not touched: a queued invocation from an
        // earlier registration still owns the reference in it.
        desc->read_ready  = false;
        desc->write_ready = false;
    }

    if (int const err = kqueue_add_filter(kq_fd_, fd, EVFILT_READ, desc))
    {
        if (err != EINVAL && err != ENODEV)
        {
            conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
            desc->registered_events = 0;
            return make_err(err);
        }

        // Write-only descriptors (e.g. an O_WRONLY pipe end on BSD)
        // refuse EVFILT_READ with EINVAL/ENODEV even though
        // EVFILT_WRITE works. Try the write filter before marking
        // the descriptor unpollable.
        {
            conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
            desc->registered_events = reactor_event_write;
            desc->ready_events_.store(0, std::memory_order_release);
        }
        if (int const werr = kqueue_add_filter(kq_fd_, fd, EVFILT_WRITE, desc))
        {
            conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
            desc->registered_events = 0;
            // EINVAL/ENODEV on both filters: a device with no kqfilter.
            // As on epoll's EPERM, adopt it unwatched.
            if (werr != EINVAL && werr != ENODEV)
                return make_err(werr);
            desc->unpollable = true;
        }
    }
    return {};
}

inline std::error_code
kqueue_scheduler::ensure_write_registered(
    int fd, reactor_descriptor_state* desc) const noexcept
{
    // Added on first need, as asio does: adoption never asks for a
    // write filter a read-only device would refuse. Adding a filter
    // reports the current state, so an fd already writable fires at
    // once and no edge is lost.
    if (desc->registered_events & reactor_event_write)
        return {};
    if (int err = kqueue_add_filter(kq_fd_, fd, EVFILT_WRITE, desc))
        return make_err(err);
    desc->registered_events |= reactor_event_write;
    return {};
}

inline void
kqueue_scheduler::deregister_descriptor(int fd) const
{
    // EV_RECEIPT reports each change separately, so a never-added
    // EVFILT_WRITE (ENOENT) does not stop the EVFILT_READ delete.
    kqueue_event changes[2];
    kqueue_set(changes[0], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, nullptr);
    kqueue_set(
        changes[1], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, nullptr);
    kqueue_event receipts[2];
    int r;
    do
    {
        r = kqueue_call(kq_fd_, changes, 2, receipts, 2, nullptr);
    }
    while (r < 0 && errno == EINTR);
    (void)r;
}

inline void
kqueue_scheduler::interrupt_reactor() const
{
    bool expected = false;
    if (user_event_armed_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel,
            std::memory_order_acquire))
    {
        kqueue_event ev;
        kqueue_set(ev, 0, EVFILT_USER, 0, NOTE_TRIGGER, nullptr);
        int r;
        do
        {
            r = kqueue_call(kq_fd_, &ev, 1, nullptr, 0, nullptr);
        }
        while (r < 0 && errno == EINTR);
        if (r < 0)
        {
            // The flag is what coalesces later interrupts into a
            // trigger already queued on the kqueue; a kevent that
            // failed queued nothing, so leaving it armed would swallow
            // every interrupt that follows. Disarming keeps the cost to
            // the interrupts already in flight -- the next one arms and
            // triggers again, instead of every one after this
            // coalescing into a trigger that does not exist.
            user_event_armed_.store(false, std::memory_order_release);
        }
    }
}

inline long
kqueue_scheduler::calculate_timeout(long requested_timeout_us) const
{
    if (requested_timeout_us == 0)
        return 0;

    auto* tsvc = timers();
    if (!tsvc)
        return requested_timeout_us;
    auto nearest = tsvc->nearest_expiry();
    if (nearest == timer_service::time_point::max())
        return requested_timeout_us;

    auto now = std::chrono::steady_clock::now();
    if (nearest <= now)
        return 0;

    auto timer_timeout_us =
        std::chrono::duration_cast<std::chrono::microseconds>(nearest - now)
            .count();

    constexpr auto long_max =
        static_cast<long long>((std::numeric_limits<long>::max)());
    auto capped_timer_us = std::min(
        std::max(timer_timeout_us, static_cast<long long>(0)), long_max);

    if (requested_timeout_us < 0)
        return static_cast<long>(capped_timer_us);

    return static_cast<long>(std::min(
        static_cast<long long>(requested_timeout_us), capped_timer_us));
}

inline void
kqueue_scheduler::run_task(lock_type& lock, context_type& ctx, long timeout_us)
{
    long effective_timeout_us =
        task_interrupted_ ? 0 : calculate_timeout(timeout_us);

    if (lock.owns_lock())
        lock.unlock();

    task_cleanup on_exit{this, &lock, ctx};

    struct timespec ts;
    struct timespec* ts_ptr = nullptr;
    if (effective_timeout_us >= 0)
    {
        ts.tv_sec  = effective_timeout_us / 1000000;
        ts.tv_nsec = (effective_timeout_us % 1000000) * 1000;
        ts_ptr     = &ts;
    }

    int nev = kqueue_call(
        kq_fd_, nullptr, 0, event_buffer_.data(),
        static_cast<int>(event_buffer_.size()), ts_ptr);
    int saved_errno = errno;

    if (nev < 0 && saved_errno != EINTR)
        detail::throw_system_error(make_err(saved_errno), "kevent");

    capy::work_queue local_ops;

    for (int i = 0; i < nev; ++i)
    {
        if (event_buffer_[i].filter == EVFILT_USER)
        {
            user_event_armed_.store(false, std::memory_order_release);
            continue;
        }

        auto* desc =
            static_cast<reactor_descriptor_state*>(
                kqueue_udata(event_buffer_[i]));
        if (!desc)
            continue;

        std::uint32_t ready = 0;

        if (event_buffer_[i].filter == EVFILT_READ)
            ready |= reactor_event_read;
        else if (event_buffer_[i].filter == EVFILT_WRITE)
            ready |= reactor_event_write;

        if (event_buffer_[i].flags & EV_ERROR)
            ready |= reactor_event_error;

        if (event_buffer_[i].flags & EV_EOF)
        {
            if (event_buffer_[i].fflags != 0 ||
                event_buffer_[i].filter == EVFILT_WRITE)
            {
                ready |= reactor_event_error;
            }
            else
            {
                // Clean peer close sets EV_EOF with fflags == 0 on
                // EVFILT_READ for both pipes (hangup) and TCP sockets
                // (FIN). Probe poll() so pipe hangups still wake
                // wait(wait_type::error) while clean TCP FIN does not
                // spuriously fail it with EIO.
                pollfd pfd{};
                pfd.fd = desc->fd;
                if (::poll(&pfd, 1, 0) > 0 &&
                    (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                    ready |= reactor_event_error;
            }
        }

#if BOOST_COROSIO_TSAN
        // kevent hands the descriptor over in the kernel, where the
        // sanitizer sees no ordering, and it checks a read-modify-write
        // before applying its acquire. This load gives it the acquire
        // that pairs with register_descriptor's release store first.
        std::ignore = desc->ready_events_.load(std::memory_order_acquire);
#endif
        desc->add_ready_events(ready);

        bool expected = false;
        if (desc->is_enqueued_.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel,
                std::memory_order_acquire))
        {
            local_ops.push(desc);
        }
    }

    // Each is already marked enqueued, so a throw below must still
    // hand them over or they never queue again.
    ctx.private_queue.splice(local_ops);

    if (auto* tsvc = timers())
        tsvc->process_expired();

    lock.lock();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_KQUEUE

#endif // BOOST_COROSIO_NATIVE_DETAIL_KQUEUE_KQUEUE_SCHEDULER_HPP
