//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_EPOLL_EPOLL_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_EPOLL_EPOLL_SCHEDULER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_EPOLL

#include <boost/corosio/detail/config.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/corosio/native/detail/reactor/reactor_signal_pipe.hpp>

#include <boost/corosio/native/detail/epoll/epoll_traits.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/make_err.hpp>

#include <boost/corosio/detail/except.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

#include <errno.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

namespace boost::corosio::detail {

/** Linux scheduler using epoll for I/O multiplexing.

    This scheduler implements the scheduler interface using Linux epoll
    for efficient I/O event notification. It uses a single reactor model
    where one thread runs epoll_wait while other threads
    wait on a condition variable for handler work. This design provides:

    - Handler parallelism: N posted handlers can execute on N threads
    - No thundering herd: condition_variable wakes exactly one thread
    - IOCP parity: Behavior matches Windows I/O completion port semantics

    When threads call run(), they first try to execute queued handlers.
    If the queue is empty and no reactor is running, one thread becomes
    the reactor and runs epoll_wait. Other threads wait on a condition
    variable until handlers are available.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL epoll_scheduler final : public reactor_scheduler
{
public:
    /** Construct the scheduler.

        Creates an epoll instance and an eventfd for reactor
        interruption. The timerfd for timer expiry is created with the
        context's first timer.

        @param ctx Reference to the owning execution_context.
        @param concurrency_hint Hint for expected thread count (unused).
    */
    epoll_scheduler(capy::execution_context& ctx, int concurrency_hint = -1);

    /// Destroy the scheduler.
    ~epoll_scheduler() override;

    epoll_scheduler(epoll_scheduler const&)            = delete;
    epoll_scheduler& operator=(epoll_scheduler const&) = delete;

    /// Shut down the scheduler, draining pending operations.
    void shutdown() override;

    /// Apply runtime configuration, resizing the event buffer.
    void configure_reactor(
        unsigned max_events,
        unsigned budget_init,
        unsigned budget_max,
        unsigned unassisted) override;

    /** Return the epoll file descriptor.

        Used by socket services to register file descriptors
        for I/O event notification.

        @return The epoll file descriptor.
    */
    int epoll_fd() const noexcept
    {
        return epoll_fd_;
    }

    /** Register a descriptor for persistent monitoring.

        The fd is registered once and stays registered until explicitly
        deregistered. Events are dispatched via reactor_descriptor_state which
        tracks pending read/write/connect operations.

        @param fd The file descriptor to register.
        @param desc Pointer to descriptor data (stored in epoll_event.data.ptr).

        @return The error if registration fails, otherwise a default
        constructed error code.
    */
    std::error_code
    register_descriptor(int fd, reactor_descriptor_state* desc) const;

    /// No-op: write readiness is watched from registration on.
    std::error_code
    ensure_write_registered(int, reactor_descriptor_state*) const noexcept
    {
        return {};
    }

    /** Deregister a persistently registered descriptor.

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
    void update_timerfd() const;
    static int timer_timeout_ms(timer_service& svc, int timeout_ms) noexcept;
    void on_timer_service_attached(timer_service& svc) override;

    int epoll_fd_;
    int event_fd_;
    int timer_fd_;

    // Watches the global signal self-pipe's read end (armed lazily by
    // register_signal_reader on the first signal registration).
    reactor_signal_pipe_reader signal_pipe_reader_;

    // Edge-triggered eventfd state
    mutable std::atomic<bool> eventfd_armed_{false};

    // Set when the earliest timer changes; flushed before epoll_wait
    mutable std::atomic<bool> timerfd_stale_{false};

    // Event buffer sized from max_events_per_poll_ (set at construction,
    // resized by configure_reactor via io_context_options).
    std::vector<epoll_event> event_buffer_;
};

inline epoll_scheduler::epoll_scheduler(capy::execution_context&, int)
    : epoll_fd_(-1)
    , event_fd_(-1)
    , timer_fd_(-1)
    , event_buffer_(max_events_per_poll_)
{
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0)
        detail::throw_system_error(make_err(errno), "epoll_create1");

    event_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (event_fd_ < 0)
    {
        int errn = errno;
        ::close(epoll_fd_);
        detail::throw_system_error(make_err(errn), "eventfd");
    }

    epoll_event ev{};
    ev.events   = EPOLLIN | EPOLLET;
    ev.data.ptr = nullptr;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, event_fd_, &ev) < 0)
    {
        int errn = errno;
        ::close(event_fd_);
        ::close(epoll_fd_);
        detail::throw_system_error(make_err(errn), "epoll_ctl");
    }

    completed_ops_.push(&task_op_);
}

inline void
epoll_scheduler::on_timer_service_attached(timer_service& svc)
{
    // Without a timerfd the epoll_wait timeout drives the timers: the
    // first timer is often made where a throw can only terminate.
    int fd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd >= 0)
    {
        // Set before registration, which orders it for every thread
        // the timerfd's events can wake.
        timer_fd_ = fd;
        epoll_event timer_ev{};
        timer_ev.events   = EPOLLIN | EPOLLERR;
        timer_ev.data.ptr = &timer_fd_;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &timer_ev) < 0)
        {
            ::close(fd);
            timer_fd_ = -1;
        }
    }
    svc.set_on_earliest_changed(timer_service::callback(this, [](void* p) {
        auto* self = static_cast<epoll_scheduler*>(p);
        self->timerfd_stale_.store(true, std::memory_order_seq_cst);
        if (self->task_running_.load(std::memory_order_seq_cst))
            self->interrupt_reactor();
    }));
}

inline epoll_scheduler::~epoll_scheduler()
{
    if (timer_fd_ >= 0)
        ::close(timer_fd_);
    if (event_fd_ >= 0)
        ::close(event_fd_);
    if (epoll_fd_ >= 0)
        ::close(epoll_fd_);
}

inline void
epoll_scheduler::shutdown()
{
    shutdown_drain();

    if (event_fd_ >= 0)
        interrupt_reactor();
}

inline void
epoll_scheduler::configure_reactor(
    unsigned max_events,
    unsigned budget_init,
    unsigned budget_max,
    unsigned unassisted)
{
    reactor_scheduler::configure_reactor(
        max_events, budget_init, budget_max, unassisted);
    event_buffer_.resize(max_events_per_poll_);
}

inline std::error_code
epoll_scheduler::register_descriptor(
    int fd, reactor_descriptor_state* desc) const
{
    // EPOLLPRI lets urgent data wake a parked wait-for-error.
    epoll_event ev{};
    ev.events =
        EPOLLIN | EPOLLOUT | EPOLLPRI | EPOLLET | EPOLLERR | EPOLLHUP;
    ev.data.ptr = desc;

    // Initialized before the add: another run thread's reactor can
    // dispatch an event for the descriptor as soon as it is added.
    // A completion queued by an earlier registration of the same state
    // may still be running, so the fields it reads change under its
    // mutex, and the mutex mode is only written when it differs.
    if (desc->mutex.enabled() != reactor_io_locking_)
        desc->mutex.set_enabled(reactor_io_locking_);
    {
        conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
        desc->registered_events = ev.events;
        desc->unpollable        = false;
        desc->fd                = fd;
        desc->scheduler_        = this;
        desc->ready_events_.store(0, std::memory_order_release);
        // object_ref_ is not touched: a queued invocation from an
        // earlier registration still owns the reference in it.
        desc->read_ready  = false;
        desc->write_ready = false;
    }

    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0)
    {
        int const err = errno;
        conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
        desc->registered_events = 0;
        // EPERM: a file type epoll cannot watch. Its I/O does not
        // block, so adopt it unwatched, as asio does.
        if (err != EPERM)
            return make_err(err);
        desc->unpollable = true;
    }
    return {};
}

inline void
epoll_scheduler::deregister_descriptor(int fd) const
{
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
}

inline void
epoll_scheduler::interrupt_reactor() const
{
    bool expected = false;
    if (eventfd_armed_.compare_exchange_strong(
            expected, true, std::memory_order_release,
            std::memory_order_relaxed))
    {
        std::uint64_t val = 1;
        ssize_t n;
        do
        {
            n = ::write(event_fd_, &val, sizeof(val));
        }
        while (n < 0 && errno == EINTR);
        if (n < 0)
        {
            // The flag is what coalesces later interrupts into a byte
            // already in the eventfd; a write that failed put no byte
            // there, so leaving it armed would swallow every interrupt
            // that follows. Disarming keeps the cost to the interrupts
            // already in flight -- the next one arms and writes again,
            // instead of every one after this coalescing into a byte
            // that does not exist.
            eventfd_armed_.store(false, std::memory_order_release);
        }
    }
}

inline void
epoll_scheduler::update_timerfd() const
{
    auto* tsvc = timers();
    if (!tsvc || timer_fd_ < 0)
        return;
    auto nearest = tsvc->nearest_expiry();

    itimerspec ts{};
    int flags = 0;

    if (nearest == timer_service::time_point::max())
    {
        // No timers — disarm by setting to 0 (relative)
    }
    else
    {
        auto now = std::chrono::steady_clock::now();
        if (nearest <= now)
        {
            // Use 1ns instead of 0 — zero disarms the timerfd
            ts.it_value.tv_nsec = 1;
        }
        else
        {
            auto nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            nearest - now)
                            .count();
            ts.it_value.tv_sec  = nsec / 1000000000;
            ts.it_value.tv_nsec = nsec % 1000000000;
            if (ts.it_value.tv_sec == 0 && ts.it_value.tv_nsec == 0)
                ts.it_value.tv_nsec = 1;
        }
    }

    if (::timerfd_settime(timer_fd_, flags, &ts, nullptr) < 0)
    {
        // Nothing else would rearm it, so the next pass retries.
        int const err = errno;
        timerfd_stale_.store(true, std::memory_order_release);
        detail::throw_system_error(make_err(err), "timerfd_settime");
    }
}

// Rounded up, so the wait never wakes before the timer is due.
inline int
epoll_scheduler::timer_timeout_ms(timer_service& svc, int timeout_ms) noexcept
{
    auto nearest = svc.nearest_expiry();
    if (nearest == timer_service::time_point::max())
        return timeout_ms;
    auto now = std::chrono::steady_clock::now();
    if (nearest <= now)
        return 0;
    auto ms =
        std::chrono::ceil<std::chrono::milliseconds>(nearest - now).count();
    ms = (std::min)(ms,
                    static_cast<decltype(ms)>(
                        (std::numeric_limits<int>::max)()));
    if (timeout_ms >= 0 && timeout_ms < ms)
        return timeout_ms;
    return static_cast<int>(ms);
}

inline void
epoll_scheduler::run_task(lock_type& lock, context_type& ctx, long timeout_us)
{
    int timeout_ms;
    if (task_interrupted_)
        timeout_ms = 0;
    else if (timeout_us < 0)
        timeout_ms = -1;
    else
    {
        long ms = timeout_us / 1000 + (timeout_us % 1000 != 0 ? 1 : 0);
        timeout_ms = static_cast<int>(
            (std::min)(ms, static_cast<long>((std::numeric_limits<int>::max)())));
    }

    if (lock.owns_lock())
        lock.unlock();

    task_cleanup on_exit{this, &lock, ctx};

    // Flush deferred timerfd programming before blocking
    if (timerfd_stale_.exchange(false, std::memory_order_seq_cst))
        update_timerfd();

    // timer_fd_ is read only once the service is seen, after which it
    // no longer changes.
    auto* tsvc             = timers();
    bool const poll_timers = tsvc && timer_fd_ < 0;
    if (poll_timers && timeout_ms != 0)
        timeout_ms = timer_timeout_ms(*tsvc, timeout_ms);

    int nfds = ::epoll_wait(
        epoll_fd_, event_buffer_.data(), static_cast<int>(event_buffer_.size()),
        timeout_ms);

    if (nfds < 0 && errno != EINTR)
        detail::throw_system_error(make_err(errno), "epoll_wait");

    // The timerfd is armed relative to when it was set, so it can fire a
    // little after a deadline. A pass that doesn't block checks the
    // clock instead, so poll() never misses a timer that is already due.
    bool check_timers = poll_timers;
    if (!check_timers && tsvc && timeout_ms == 0)
    {
        auto const nearest = tsvc->nearest_expiry();
        check_timers       = nearest != (timer_service::time_point::max)() &&
            nearest <= std::chrono::steady_clock::now();
    }
    capy::work_queue local_ops;

    for (int i = 0; i < nfds; ++i)
    {
        if (event_buffer_[i].data.ptr == nullptr)
        {
            std::uint64_t val;
            // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
            [[maybe_unused]] auto r = ::read(event_fd_, &val, sizeof(val));
            eventfd_armed_.store(false, std::memory_order_relaxed);
            continue;
        }

        if (event_buffer_[i].data.ptr == &timer_fd_)
        {
            std::uint64_t expirations;
            // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
            [[maybe_unused]] auto r =
                ::read(timer_fd_, &expirations, sizeof(expirations));
            check_timers = true;
            continue;
        }

        auto* desc =
            static_cast<reactor_descriptor_state*>(event_buffer_[i].data.ptr);

        // EPOLLHUP maps to no reactor_event_* bit, so a HUP the widening
        // below did not translate would take no branch in
        // invoke_deferred_io() and, the registration being
        // edge-triggered, never get another chance.
        //
        // HUP without OUT means a non-socket: a pipe or tty whose peer
        // closed, with or without data still unread (HUP alone, or
        // IN|HUP). Treat it as readable, writable and faulted, the way
        // poll() and io_uring report it. Sockets carry at least OUT with
        // HUP (a fresh unconnected stream socket reports HUP|OUT), so
        // they take the plain widening, where forcing IN costs at most
        // one spurious EAGAIN.
        std::uint32_t ev = event_buffer_[i].events;
        if ((ev & (EPOLLHUP | EPOLLOUT)) == EPOLLHUP)
            ev |= EPOLLIN | EPOLLOUT | EPOLLERR;
        else if (ev & EPOLLHUP)
            ev |= EPOLLIN | EPOLLOUT;
        desc->add_ready_events(ev);

        bool expected = false;
        if (desc->is_enqueued_.compare_exchange_strong(
                expected, true, std::memory_order_release,
                std::memory_order_relaxed))
        {
            local_ops.push(desc);
        }
    }

    // Each is already marked enqueued, so a throw below must still
    // hand them over or they never queue again.
    ctx.private_queue.splice(local_ops);

    if (check_timers)
    {
        if (auto* svc = timers())
            svc->process_expired();
        update_timerfd();
    }

    lock.lock();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_EPOLL

#endif // BOOST_COROSIO_NATIVE_DETAIL_EPOLL_EPOLL_SCHEDULER_HPP
