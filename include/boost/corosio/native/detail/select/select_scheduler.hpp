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

#include <poll.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>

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

        @throws std::system_error if the self-pipe cannot be created,
            or with `EMFILE` if its read end is at or above FD_SETSIZE,
            which an fd_set cannot hold.
    */
    select_scheduler(capy::execution_context& ctx, int concurrency_hint = -1);

    /// Destroy the scheduler.
    ~select_scheduler() override;

    select_scheduler(select_scheduler const&)            = delete;
    select_scheduler& operator=(select_scheduler const&) = delete;

    /// Shut down the scheduler, draining pending operations.
    void shutdown() override;

    /** Register a descriptor for persistent monitoring.

        The fd is added to the flat descriptor table and included in
        subsequent select() calls when operations are parked on it.
        The reactor is interrupted so a blocked select() rebuilds its
        fd_sets.

        @param fd The file descriptor to register.
        @param desc Pointer to descriptor state for this fd.

        @return The error if the fd cannot be tracked, otherwise a
        default constructed error code.
    */
    std::error_code
    register_descriptor(int fd, reactor_descriptor_state* desc) const noexcept;

    /// No-op: write readiness is watched from registration on.
    std::error_code
    ensure_write_registered(int, reactor_descriptor_state*) const noexcept
    {
        return {};
    }

    /** Deregister a persistently registered descriptor.

        @param fd The file descriptor to deregister.
    */
    void deregister_descriptor(int fd) const noexcept;

    /** Interrupt the reactor so it rebuilds its fd_sets.

        Called when a write, connect, or write-wait op is registered
        after the reactor's snapshot was taken. Without this,
        select() may block not watching for writability on the fd.
    */
    void notify_reactor() const noexcept;

    /// Watch the read end of the POSIX signal self-pipe (see scheduler.hpp).
    [[nodiscard]] std::error_code register_signal_reader(int read_fd) override
    {
        return register_descriptor(read_fd, signal_pipe_reader_.arm());
    }

private:
    void on_timer_service_attached(timer_service& svc) override
    {
        svc.set_on_earliest_changed(timer_service::callback(this, [](void* p) {
            static_cast<select_scheduler*>(p)->wake_if_running();
        }));
    }

    void run_task(lock_type& lock, context_type& ctx, long timeout_us) override;
    void interrupt_reactor() const override;
    void wake_if_running() const noexcept;

    /// Rebuild the poll set a blocked select() was given.
    void notify_reparked() const override
    {
        wake_if_running();
    }
    long calculate_timeout(long requested_timeout_us) const;

    // Watches the global signal self-pipe's read end (armed lazily by
    // register_signal_reader on the first signal registration).
    reactor_signal_pipe_reader signal_pipe_reader_;

    // Self-pipe for interrupting select()
    int pipe_fds_[2]; // [0]=read, [1]=write

    // Isolated on its own cache line so multi-threaded TTAS loads do
    // not false-share with pipe_fds_ or the descriptor table.
    alignas(64) mutable std::atomic<bool> pipe_armed_{false};

    // Flat O(1) descriptor registry indexed directly by fd
    // (< select_traits::max_descriptor), paired with a dense active-fd
    // array for cache-contiguous snapshotting. Guarded by mutex_.
    alignas(64) mutable reactor_descriptor_state*
        desc_by_fd_[select_traits::max_descriptor]{};
    mutable int active_fds_[select_traits::max_descriptor]{};
    mutable int pos_by_fd_[select_traits::max_descriptor]{};
    mutable int active_count_ = 0;
};

inline select_scheduler::select_scheduler(capy::execution_context&, int)
    : pipe_fds_{-1, -1}
{
#if BOOST_COROSIO_HAS_ATOMIC_CLOEXEC
    if (::pipe2(pipe_fds_, O_CLOEXEC) < 0)
#else
    if (::pipe(pipe_fds_) < 0)
#endif
        detail::throw_system_error(make_err(errno), "pipe");

    // The read end goes into an fd_set.
    if (pipe_fds_[0] >= select_traits::max_descriptor)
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
    int fd, reactor_descriptor_state* desc) const noexcept
{
    if (fd < 0 || fd >= select_traits::max_descriptor)
        return make_err(EMFILE);

    // A completion queued by an earlier registration of the same state
    // may still be running, so the fields it reads change under its
    // mutex, and the mutex mode is only written when it differs.
    if (desc->mutex.enabled() != reactor_io_locking_)
        desc->mutex.set_enabled(reactor_io_locking_);
    {
        conditionally_enabled_mutex::scoped_lock lock(desc->mutex);
        desc->registered_events = reactor_event_read | reactor_event_write;
        desc->unpollable        = false;
        desc->fd                = fd;
        desc->scheduler_        = this;
        desc->ready_events_.store(0, std::memory_order_release);
        // object_ref_ is not touched: a queued invocation from an
        // earlier registration still owns the reference in it.
        desc->read_ready     = false;
        desc->write_ready    = false;
        desc->urgent_pending = false;
    }

    {
        mutex_type::scoped_lock lock(mutex_);
        if (desc_by_fd_[fd] == nullptr)
        {
            int const pos    = active_count_++;
            active_fds_[pos] = fd;
            pos_by_fd_[fd]   = pos;
        }
        desc_by_fd_[fd] = desc;
    }

    wake_if_running();
    return {};
}

inline void
select_scheduler::deregister_descriptor(int fd) const noexcept
{
    if (fd < 0 || fd >= select_traits::max_descriptor)
        return;

    mutex_type::scoped_lock lock(mutex_);
    if (desc_by_fd_[fd] == nullptr)
        return;

    desc_by_fd_[fd] = nullptr;
    int const pos   = pos_by_fd_[fd];
    int const last  = --active_count_;
    if (pos != last)
    {
        int const moved_fd   = active_fds_[last];
        active_fds_[pos]     = moved_fd;
        pos_by_fd_[moved_fd] = pos;
    }
}

inline void
select_scheduler::notify_reactor() const noexcept
{
    wake_if_running();
}

inline void
select_scheduler::wake_if_running() const noexcept
{
#if BOOST_COROSIO_TSAN
    interrupt_reactor();
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (task_running_.load(std::memory_order_seq_cst))
        interrupt_reactor();
#endif
}

inline void
select_scheduler::interrupt_reactor() const
{
    if (pipe_armed_.load(std::memory_order_seq_cst))
        return;

    bool expected = false;
    if (pipe_armed_.compare_exchange_strong(
            expected, true, std::memory_order_seq_cst,
            std::memory_order_seq_cst))
    {
        char byte = 1;
        ssize_t r;
        do
        {
            r = ::write(pipe_fds_[1], &byte, 1);
        }
        while (r < 0 && errno == EINTR);
        if (r < 0)
        {
            // A failed write placed no byte in the self-pipe; disarm so
            // the next interrupt retries rather than coalescing into a
            // byte that was never written.
            pipe_armed_.store(false, std::memory_order_release);
        }
    }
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
        std::chrono::ceil<std::chrono::microseconds>(nearest - now).count();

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
#if !BOOST_COROSIO_TSAN
    // Pairs with wake_if_running()'s seq_cst fence so reactor_scheduler's
    // task_running_ store is ordered before timer/descriptor reads on
    // weakly-ordered targets (PowerPC, RISC-V).
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif

    // Drain and disarm before reading timers or snapshotting descriptors:
    // any interrupt whose state change preceded pipe_armed_.store(false)
    // is observed in the snapshot/timeout below, while any interrupt that
    // arrives after sees pipe_armed_ == false and writes a fresh byte.
    if (pipe_armed_.load(std::memory_order_acquire))
    {
        char buf[256];
        for (;;)
        {
            ssize_t const n = ::read(pipe_fds_[0], buf, sizeof(buf));
            if (n < static_cast<ssize_t>(sizeof(buf)))
            {
                if (n < 0 && errno == EINTR)
                    continue;
                break;
            }
        }
        pipe_armed_.store(false, std::memory_order_seq_cst);
    }

    long effective_timeout_us =
        task_interrupted_ ? 0 : calculate_timeout(timeout_us);

    struct fd_entry
    {
        int fd;
        reactor_descriptor_state* desc;
        std::uint32_t want;
        bool watch_hangup;
        // Only a write is parked to see the hangup, no wait for errors.
        bool write_side;
    };
    fd_entry snapshot[select_traits::max_descriptor];
    int snapshot_count = 0;

    if (!lock.owns_lock())
        lock.lock();

    int const count = active_count_;
    for (int i = 0; i < count; ++i)
    {
        int const fd     = active_fds_[i];
        auto* const desc = desc_by_fd_[fd];
        conditionally_enabled_mutex::scoped_lock desc_lock(desc->mutex);
        std::uint32_t const io =
            ((!desc->read_ops.empty() || desc->wait_read_op)
                 ? reactor_event_read
                 : 0) |
            ((!desc->write_ops.empty() || desc->connect_op ||
              desc->wait_write_op)
                 ? reactor_event_write
                 : 0);
        // Urgent data stays exceptional until a read passes it; past
        // the first report only a wait for errors still watches it.
        std::uint32_t const want = io |
            ((desc->wait_error_op || (io && !desc->urgent_pending))
                 ? reactor_event_priority
                 : 0);
        if (want != 0)
        {
            snapshot[snapshot_count].fd   = fd;
            snapshot[snapshot_count].desc = desc;
            snapshot[snapshot_count].want = want;
            snapshot[snapshot_count].watch_hangup =
                !(io & reactor_event_read) &&
                (desc->wait_error_op || desc->wait_write_op ||
                 !desc->write_ops.empty());
            snapshot[snapshot_count].write_side = !desc->wait_error_op;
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

    // A hangup or a reset reaches select only through the read set: the
    // exceptional set carries urgent data alone, and a full AF_UNIX
    // socket never turns writable. A parked error wait, write wait or
    // write with no read interest watches the read set too, unless
    // unread data would keep it level-ready and spin the loop; it then
    // sees the hangup once the data is read. A write asks about the
    // hangup on its own side: macOS reports the peer's FIN as a hangup
    // to a reader, though the socket can still send.
    pollfd hangup_probe[2 * select_traits::max_descriptor];
    int hangup_count = 0;
    for (int i = 0; i < snapshot_count; ++i)
    {
        if (!snapshot[i].watch_hangup)
            continue;
        hangup_probe[hangup_count++] = {snapshot[i].fd, POLLIN, 0};
        if (snapshot[i].write_side)
            hangup_probe[hangup_count++] = {snapshot[i].fd, POLLOUT, 0};
    }
    if (hangup_count > 0)
    {
        int r;
        do
        {
            r = ::poll(hangup_probe, static_cast<nfds_t>(hangup_count), 0);
        }
        while (r < 0 && errno == EINTR);
        constexpr short gone = POLLHUP | POLLERR | POLLNVAL;
        for (int i = 0, j = 0; i < snapshot_count; ++i)
        {
            if (!snapshot[i].watch_hangup)
                continue;
            short const in_rev  = hangup_probe[j++].revents;
            short const hup_rev =
                snapshot[i].write_side ? hangup_probe[j++].revents : in_rev;
            snapshot[i].watch_hangup =
                r < 0 || (hup_rev & gone) || !(in_rev & POLLIN);
        }
    }

    for (int i = 0; i < snapshot_count; ++i)
    {
        int fd = snapshot[i].fd;
        if ((snapshot[i].want & reactor_event_read) || snapshot[i].watch_hangup)
            FD_SET(fd, &read_fds);
        if (snapshot[i].want & reactor_event_write)
            FD_SET(fd, &write_fds);
        if (snapshot[i].want & reactor_event_priority)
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

    if (ready < 0)
    {
        if (errno != EINTR && errno != EBADF)
            detail::throw_system_error(make_err(errno), "select");
        ready = 0;
    }

    // Process timers outside the lock
    if (auto* tsvc = timers(); tsvc && !tsvc->empty())
        tsvc->process_expired();

    capy::work_queue local_ops;

    if (ready > 0)
    {
        if (FD_ISSET(pipe_fds_[0], &read_fds))
        {
            char buf[256];
            for (;;)
            {
                ssize_t const n = ::read(pipe_fds_[0], buf, sizeof(buf));
                if (n < static_cast<ssize_t>(sizeof(buf)))
                {
                    if (n < 0 && errno == EINTR)
                        continue;
                    break;
                }
            }
            --ready;
        }

        for (int i = 0; ready > 0 && i < snapshot_count; ++i)
        {
            int fd                         = snapshot[i].fd;
            reactor_descriptor_state* desc = snapshot[i].desc;

            std::uint32_t flags = 0;
            // The read set fired for a hangup watch: let the parked write
            // or write wait try again as well.
            if (FD_ISSET(fd, &read_fds))
                flags |= snapshot[i].watch_hangup
                    ? (reactor_event_read | reactor_event_write)
                    : reactor_event_read;
            if (FD_ISSET(fd, &write_fds))
                flags |= reactor_event_write;
            // On POSIX the exceptional set carries urgent data alone.
            if (FD_ISSET(fd, &except_fds))
                flags |= reactor_event_priority;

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
