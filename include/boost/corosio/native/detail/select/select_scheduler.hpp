//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_SELECT_SELECT_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_SELECT_SELECT_SCHEDULER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_SELECT

#include <boost/corosio/detail/config.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/corosio/native/detail/reactor/reactor_signal_pipe.hpp>

#include <boost/corosio/native/detail/select/select_traits.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/make_err.hpp>

#include <boost/corosio/detail/except.hpp>

#include <sys/select.h>
#include <poll.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <unordered_map>

namespace boost::corosio::detail {

struct select_op;

/** POSIX scheduler using select() for I/O multiplexing.

    This scheduler implements the scheduler interface using the POSIX select()
    call for I/O event notification. It inherits the shared reactor threading
    model from reactor_scheduler: signal state machine, inline completion
    budget, work counting, and the do_one event loop.

    The design mirrors epoll_scheduler for behavioral consistency:
    - Same single-reactor thread coordination model
    - Same deferred I/O pattern (reactor marks ready; workers do I/O)
    - Same timer integration pattern

    Known Limitations:
    - FD_SETSIZE (~1024) limits maximum concurrent connections
    - O(n) scanning: rebuilds fd_sets each iteration
    - Level-triggered only (no edge-triggered mode)

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL select_scheduler final : public reactor_scheduler
{
public:
    /** Construct the scheduler.

        Creates a self-pipe for reactor interruption.

        @param ctx Reference to the owning execution_context.
        @param concurrency_hint Hint for expected thread count (unused).
    */
    select_scheduler(capy::execution_context& ctx, int concurrency_hint = -1);

    /// Destroy the scheduler.
    ~select_scheduler() override;

    select_scheduler(select_scheduler const&)            = delete;
    select_scheduler& operator=(select_scheduler const&) = delete;

    /// Shut down the scheduler, draining pending operations.
    void shutdown() override;

    /** Return the maximum file descriptor value supported.

        Returns FD_SETSIZE - 1, the maximum fd value that can be
        monitored by select(). Operations with fd >= FD_SETSIZE
        will fail with EINVAL.

        @return The maximum supported file descriptor value.
    */
    static constexpr int max_fd() noexcept
    {
        return FD_SETSIZE - 1;
    }

    /** Register a descriptor for persistent monitoring.

        The fd is added to the registered_descs_ map and will be
        included in subsequent select() calls. The reactor is
        interrupted so a blocked select() rebuilds its fd_sets.

        @param fd The file descriptor to register.
        @param desc Pointer to descriptor state for this fd.

        @return The error if the fd cannot be tracked, otherwise a
        default constructed error code.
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

    /** Interrupt the reactor so it rebuilds its fd_sets.

        Called when a write, connect, or write-wait op is registered
        after the reactor's snapshot was taken. Without this,
        select() may block not watching for writability on the fd.
    */
    void notify_reactor() const;

    /// Watch the read end of the POSIX signal self-pipe (see scheduler.hpp).
    [[nodiscard]] std::error_code register_signal_reader(int read_fd) override
    {
        return register_descriptor(read_fd, signal_pipe_reader_.arm());
    }

private:
    void run_task(lock_type& lock, context_type& ctx, long timeout_us) override;
    void interrupt_reactor() const override;

    /// Rebuild the poll set a blocked select() was given.
    void notify_reparked() const override
    {
        interrupt_reactor();
    }
    long calculate_timeout(long requested_timeout_us) const;

    // Watches the global signal self-pipe's read end (armed lazily by
    // register_signal_reader on the first signal registration).
    reactor_signal_pipe_reader signal_pipe_reader_;

    // Self-pipe for interrupting select()
    int pipe_fds_[2]; // [0]=read, [1]=write

    // Per-fd tracking for fd_set building
    mutable std::unordered_map<int, reactor_descriptor_state*>
        registered_descs_;
    mutable int max_fd_ = -1;
};

inline select_scheduler::select_scheduler(capy::execution_context&, int)
    : pipe_fds_{-1, -1}
    , max_fd_(-1)
{
    if (::pipe(pipe_fds_) < 0)
        detail::throw_system_error(make_err(errno), "pipe");

    if (pipe_fds_[0] >= FD_SETSIZE)
    {
        ::close(pipe_fds_[0]);
        ::close(pipe_fds_[1]);
        detail::throw_system_error(make_err(EMFILE), "pipe");
    }

    for (int i = 0; i < 2; ++i)
    {
        int flags = ::fcntl(pipe_fds_[i], F_GETFL, 0);
        if (flags == -1)
        {
            int errn = errno;
            ::close(pipe_fds_[0]);
            ::close(pipe_fds_[1]);
            detail::throw_system_error(make_err(errn), "fcntl F_GETFL");
        }
        if (::fcntl(pipe_fds_[i], F_SETFL, flags | O_NONBLOCK) == -1)
        {
            int errn = errno;
            ::close(pipe_fds_[0]);
            ::close(pipe_fds_[1]);
            detail::throw_system_error(make_err(errn), "fcntl F_SETFL");
        }
        if (::fcntl(pipe_fds_[i], F_SETFD, FD_CLOEXEC) == -1)
        {
            int errn = errno;
            ::close(pipe_fds_[0]);
            ::close(pipe_fds_[1]);
            detail::throw_system_error(make_err(errn), "fcntl F_SETFD");
        }
    }

    completed_ops_.push(&task_op_);
}

inline select_scheduler::~select_scheduler()
{
    if (pipe_fds_[0] >= 0)
        ::close(pipe_fds_[0]);
    if (pipe_fds_[1] >= 0)
        ::close(pipe_fds_[1]);
}

inline void
select_scheduler::shutdown()
{
    shutdown_drain();

    if (pipe_fds_[1] >= 0)
        interrupt_reactor();
}

inline std::error_code
select_scheduler::register_descriptor(
    int fd, reactor_descriptor_state* desc) const
{
    if (fd < 0 || fd >= FD_SETSIZE)
        return make_err(EMFILE);

    // A completion queued by an earlier registration of the same state
    // may still be running, so the fields it reads change under its
    // mutex, and the mutex mode is only written when it differs.
    if (desc->mutex.enabled() != reactor_io_locking_)
        desc->mutex.set_enabled(reactor_io_locking_);
    {
        conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
        desc->registered_events = reactor_event_read | reactor_event_write;
        desc->unpollable        = false; // the state is reused across adoptions
        desc->fd                = fd;
        desc->scheduler_        = this;
        desc->ready_events_.store(0, std::memory_order_release);
        // object_ref_ is not touched: a queued invocation from an
        // earlier registration still owns the reference in it.
        desc->read_ready  = false;
        desc->write_ready = false;
    }

    {
        mutex_type::scoped_lock lock(mutex_);
        try
        {
            registered_descs_[fd] = desc;
        }
        catch (std::bad_alloc const&)
        {
            return make_err(ENOMEM);
        }
        if (fd > max_fd_)
            max_fd_ = fd;
    }

    interrupt_reactor();
    return {};
}

inline void
select_scheduler::deregister_descriptor(int fd) const
{
    mutex_type::scoped_lock lock(mutex_);

    auto it = registered_descs_.find(fd);
    if (it == registered_descs_.end())
        return;

    registered_descs_.erase(it);

    if (fd == max_fd_)
    {
        max_fd_ = pipe_fds_[0];
        for (auto& [registered_fd, state] : registered_descs_)
        {
            if (registered_fd > max_fd_)
                max_fd_ = registered_fd;
        }
    }
}

inline void
select_scheduler::notify_reactor() const
{
    interrupt_reactor();
}

inline void
select_scheduler::interrupt_reactor() const
{
    char byte = 1;
    ssize_t r;
    do
    {
        r = ::write(pipe_fds_[1], &byte, 1);
    }
    while (r < 0 && errno == EINTR);
    (void)r;
}

inline long
select_scheduler::calculate_timeout(long requested_timeout_us) const
{
    if (requested_timeout_us == 0)
        return 0; // LCOV_EXCL_LINE run_task passes 0 via task_interrupted_, never through this argument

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

    // macOS/BSD select() rejects tv_sec >= 100'000'000 with EINVAL.
    constexpr long long max_select_us = 3600LL * 24 * 1000000;
    constexpr auto max_cap = (std::min)(
        static_cast<long long>((std::numeric_limits<long>::max)()),
        max_select_us);
    auto capped_timer_us =
        (std::min)((std::max)(static_cast<long long>(timer_timeout_us),
                              static_cast<long long>(0)),
                   max_cap);

    if (requested_timeout_us < 0)
        return static_cast<long>(capped_timer_us);

    return static_cast<long>(
        (std::min)(static_cast<long long>(requested_timeout_us),
                   capped_timer_us));
}

inline void
select_scheduler::run_task(lock_type& lock, context_type& ctx, long timeout_us)
{
    long effective_timeout_us =
        task_interrupted_ ? 0 : calculate_timeout(timeout_us);

    // Snapshot registered descriptors while holding lock.
    // Record which directions each fd needs monitored to avoid a hot
    // loop: select is level-triggered, so a writable socket (nearly
    // always writable) or an always-readable fd (/dev/zero, a pipe at
    // EOF) would return select() immediately every iteration if
    // unconditionally added. Membership in both sets is opt-in: a
    // parked op or wait in a direction opts that direction in. The
    // exceptional set is opt-in too, for any parked op or wait:
    // Darwin reports a character device (/dev/zero, /dev/null) as
    // exceptional on every call.
    struct fd_entry
    {
        int fd;
        reactor_descriptor_state* desc;
        std::uint32_t want;
    };
    fd_entry snapshot[FD_SETSIZE];
    int snapshot_count = 0;

    // The caller may have released the lock to hand queued work to a
    // peer, and deregister_descriptor() erases from this map under it.
    if (!lock.owns_lock())
        lock.lock();

    for (auto& [fd, desc] : registered_descs_)
    {
        if (snapshot_count < FD_SETSIZE)
        {
            conditionally_enabled_mutex::scoped_lock desc_lock(desc->mutex);
            snapshot[snapshot_count].fd   = fd;
            snapshot[snapshot_count].desc = desc;
            snapshot[snapshot_count].want =
                ((desc->read_op || desc->wait_read_op) ? reactor_event_read
                                                       : 0) |
                ((desc->write_op || desc->connect_op || desc->wait_write_op)
                     ? reactor_event_write
                     : 0) |
                (desc->wait_error_op ? reactor_event_error : 0);
            ++snapshot_count;
        }
    }

    if (lock.owns_lock())
        lock.unlock();

    task_cleanup on_exit{this, &lock, ctx};

    fd_set read_fds, write_fds, except_fds;
    FD_ZERO(&read_fds);
    FD_ZERO(&write_fds);
    FD_ZERO(&except_fds);

    FD_SET(pipe_fds_[0], &read_fds);
    int nfds = pipe_fds_[0];

    for (int i = 0; i < snapshot_count; ++i)
    {
        int fd = snapshot[i].fd;
        if (snapshot[i].want & reactor_event_read)
        {
            FD_SET(fd, &read_fds);
        }
        else if (snapshot[i].want & reactor_event_error)
        {
            // POSIX select() reports socket errors (e.g. peer RST) and
            // pipe hangups via readability rather than except_fds.
            // Watch read_fds unless unread normal data is already
            // sitting in the buffer (which would cause a busy loop).
            pollfd pfd{};
            pfd.fd     = fd;
            pfd.events = POLLIN | POLLPRI;
            if (::poll(&pfd, 1, 0) <= 0 ||
                (pfd.revents & (POLLERR | POLLHUP | POLLPRI | POLLNVAL)))
                FD_SET(fd, &read_fds);
        }
        if (snapshot[i].want & reactor_event_write)
            FD_SET(fd, &write_fds);
        if (snapshot[i].want != 0)
            FD_SET(fd, &except_fds);
        if (fd > nfds)
            nfds = fd;
    }

    struct timeval tv;
    struct timeval* tv_ptr = nullptr;
    if (effective_timeout_us >= 0)
    {
        constexpr long long max_select_us = 3600LL * 24 * 1000000;
        long long clamped_us =
            (std::min)(static_cast<long long>(effective_timeout_us),
                       max_select_us);
        tv.tv_sec  = static_cast<decltype(tv.tv_sec)>(clamped_us / 1000000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(clamped_us % 1000000);
        tv_ptr     = &tv;
    }

    int ready = ::select(nfds + 1, &read_fds, &write_fds, &except_fds, tv_ptr);

    // EINTR: signal interrupted select(), just retry.
    // EBADF: an fd was closed between snapshot and select(); retry
    // with a fresh snapshot from registered_descs_.
    // Both fall through with no ready descriptors rather than
    // returning: the caller handed this function an owned lock that
    // only the epilogue below re-acquires.
    if (ready < 0)
    {
        if (errno != EINTR && errno != EBADF)
            detail::throw_system_error(make_err(errno), "select");
        ready = 0;
    }

    // Process timers outside the lock
    if (auto* tsvc = timers())
        tsvc->process_expired();

    capy::work_queue local_ops;

    if (ready > 0)
    {
        if (FD_ISSET(pipe_fds_[0], &read_fds))
        {
            char buf[256];
            while (::read(pipe_fds_[0], buf, sizeof(buf)) > 0)
            {
            }
        }

        for (int i = 0; i < snapshot_count; ++i)
        {
            int fd                         = snapshot[i].fd;
            reactor_descriptor_state* desc = snapshot[i].desc;

            std::uint32_t flags = 0;
            if (FD_ISSET(fd, &read_fds))
            {
                if (snapshot[i].want & reactor_event_read)
                    flags |= reactor_event_read;
                if (snapshot[i].want & reactor_event_error)
                {
                    pollfd pfd{};
                    pfd.fd     = fd;
                    pfd.events = POLLPRI;
                    if (::poll(&pfd, 1, 0) > 0 &&
                        (pfd.revents & (POLLERR | POLLHUP | POLLPRI | POLLNVAL)))
                        flags |= reactor_event_error;
                }
            }
            if (FD_ISSET(fd, &write_fds))
                flags |= reactor_event_write;
            if (FD_ISSET(fd, &except_fds))
                flags |= reactor_event_error;

            if (flags == 0)
                continue;

            desc->add_ready_events(flags);

            bool expected = false;
            if (desc->is_enqueued_.compare_exchange_strong(
                    expected, true, std::memory_order_release,
                    std::memory_order_relaxed))
            {
                local_ops.push(desc);
            }
        }
    }

    lock.lock();

    completed_ops_.splice(local_ops);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_SELECT

#endif // BOOST_COROSIO_NATIVE_DETAIL_SELECT_SELECT_SCHEDULER_HPP
