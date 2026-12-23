//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SCHEDULER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

// Include before any project headers open a namespace — prevents the
// boost::corosio::uring tag variable from shadowing struct ::io_uring.
#include <liburing.h>

#include <boost/corosio/detail/conditionally_enabled_event.hpp>
#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/except.hpp>
#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/posix/posix_signal_service.hpp>
#include <boost/capy/ex/work.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <initializer_list>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

namespace boost::corosio::detail {

/** Block SIGPIPE on the calling thread for the current scope.

    A queued pipe write can execute inline while this thread is in
    the kernel submitting SQEs; if the pipe's reader is already gone
    the kernel raises a thread-directed SIGPIPE, which kills any
    process that has not ignored the signal. The write's CQE still
    reports `EPIPE`, so the signal carries no information the
    completion path does not already deliver. The destructor consumes
    any SIGPIPE raised while blocked and restores the caller's mask.
*/
class scoped_sigpipe_block
{
    sigset_t old_{};
    bool restore_ = false;

public:
    /// Consume any SIGPIPE raised in scope and restore the mask.
    ~scoped_sigpipe_block()
    {
        if (!restore_)
            return;
        if (!sigismember(&old_, SIGPIPE))
        {
            // Only consume what this scope could have generated; a
            // caller who blocked SIGPIPE keeps their pending state.
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGPIPE);
            timespec zero{};
            while (::sigtimedwait(&set, nullptr, &zero) == SIGPIPE)
            {
            }
        }
        ::pthread_sigmask(SIG_SETMASK, &old_, nullptr);
    }

    /// Construct and block SIGPIPE for the calling thread.
    scoped_sigpipe_block() noexcept
    {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGPIPE);
        restore_ = ::pthread_sigmask(SIG_BLOCK, &set, &old_) == 0;
    }

    scoped_sigpipe_block(scoped_sigpipe_block const&)            = delete;
    scoped_sigpipe_block& operator=(scoped_sigpipe_block const&) = delete;
};

// Forward-declared so the out-of-line inline definitions below the class
// can reference the frame stack without a circular dependency.
struct uring_scheduler_frame;

/** io_uring scheduler — proactor model on Linux 6.x+.

    Owns one io_uring per io_context. Lazy batched submit;
    cross-thread post wakes a registered eventfd via multishot
    POLL_ADD.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class BOOST_COROSIO_DECL uring_scheduler final
    : public scheduler
{
public:
    using mutex_type = conditionally_enabled_mutex;
    using lock_type  = mutex_type::scoped_lock;
    using event_type = conditionally_enabled_event;

    uring_scheduler(capy::execution_context& ctx, int concurrency_hint = -1);
    ~uring_scheduler() override;
    uring_scheduler(uring_scheduler const&)            = delete;
    uring_scheduler& operator=(uring_scheduler const&) = delete;

    void shutdown() override;

    void post(std::coroutine_handle<>) const override;
    void post(scheduler_op*) const override;
    void post(capy::work_item&&) const override;

    bool running_in_this_thread() const noexcept override;
    void stop() override;
    bool stopped() const noexcept override;
    void restart() override;
    std::size_t run() override;
    std::size_t run_one() override;
    std::size_t wait_one(long usec) override;
    std::size_t poll() override;
    std::size_t poll_one() override;
    void work_started() noexcept override;
    void work_finished() noexcept override;

    /** Increment outstanding work for a newly submitted I/O operation.

        In single-threaded mode on the scheduler thread, batches the
        increment into `private_outstanding_work` so `work_cleanup`
        cancels it against the running handler's own work unit without
        atomic operations.
    */
    void work_started_for_io() noexcept;

    /** Queue an already-counted completion op.

        On a thread running this scheduler, appends to `private_queue`
        without acquiring `dispatch_mutex_`; otherwise locks
        `dispatch_mutex_` and pushes to `completed_ops_`.
    */
    void post_deferred(scheduler_op* op) const noexcept;

    /// Watch the read end of the POSIX signal self-pipe (see scheduler.hpp).
    /// Submits a multishot POLL on @p read_fd; on readiness the drain+deliver
    /// runs in dispatch context via signal_drain_op_.
    [[nodiscard]] std::error_code register_signal_reader(int read_fd) override;

    /// Return the underlying liburing ring.
    struct ::io_uring* ring() noexcept
    {
        return &ring_;
    }

    /// Return the dispatch mutex (protects completed_ops_ / cond_).
    mutex_type& dispatch_mutex() const noexcept
    {
        return dispatch_mutex_;
    }

    /// Return the ring mutex (serialises userspace SQ/CQ access).
    mutex_type& ring_mutex() const noexcept
    {
        return ring_mutex_;
    }

    /** Reset the calling thread's inline-budget for this scheduler.

        Called at the top of each dispatched op in `do_one` so each
        op handler gets a fresh budget for inline speculative
        completions. Walks the frame stack; no-op if this scheduler
        isn't on the stack (i.e. called from a non-run thread).
    */
    void reset_inline_budget() const noexcept;

    /** Consume one unit of inline budget if available.

        @return `true` if budget was available and consumed; `false`
            if the budget is exhausted or this scheduler is not on
            the calling thread's run stack.
    */
    bool try_consume_inline_budget() const noexcept;

    /// Exchange the submit-batch posted flag. Returns the prior value.
    /// Caller MUST hold ring_mutex_.
    bool submit_op_posted_exchange(bool desired) const noexcept
    {
        return submit_op_posted_.exchange(desired, std::memory_order_relaxed);
    }

    /** Check whether a stream write should join the queued batch.

        A write that would otherwise be issued directly can instead
        ride the batch submit's kernel entry. Only a single running
        thread joins: with more, the batch may run on another thread,
        which would then own this write's completion. The answer is a
        hint and may be stale.

        @return `true` if a batch submit is queued and exactly one
            thread is running the scheduler.
    */
    bool write_may_join_batch() const noexcept
    {
        return submit_op_posted_.load(std::memory_order_relaxed) &&
            runners_.load(std::memory_order_relaxed) == 1;
    }

    /// Return the number of threads running the scheduler.
    int runners() const noexcept
    {
        return runners_.load(std::memory_order_relaxed);
    }

    /// Record a thread entering a run function.
    void runner_entered() const noexcept
    {
        runners_.fetch_add(1, std::memory_order_relaxed);
    }

    /// Record a thread leaving a run function.
    void runner_exited() const noexcept
    {
        runners_.fetch_sub(1, std::memory_order_relaxed);
    }

    /// Return a reference to the mutable embedded submit_sqes_op.
    scheduler_op& submit_op_ref() const noexcept
    {
        return submit_op_;
    }

    /// Mark a scheduler_op as an internal scheduler housekeeping op.
    /// `do_one` executes internal ops without counting them as user
    /// handler completions.
    static void mark_internal(scheduler_op& op) noexcept
    {
        op.resume = &do_internal_work_resume;
    }

    /// Increment the io_uring in-flight counter. Callers prep an SQE
    /// whose CQE must be reaped. Excluded: the wakeup-eventfd poll,
    /// which stays armed for the ring's lifetime.
    void inflight_inc() const noexcept
    {
        uring_inflight_.fetch_add(1, std::memory_order_release);
    }

    /** Return the current io_uring in-flight counter.

        Test-only helper: `uring_inflight_` is an internal accounting
        counter with no bearing on the public API. It is exposed solely
        so tests can assert the counter stays balanced across op
        submission and teardown. Not thread-safe with
        respect to a concurrently running scheduler; call it from a quiesced
        context.

        @return The number of SQEs currently counted as in flight.
    */
    std::int64_t inflight() const noexcept
    {
        return uring_inflight_.load(std::memory_order_acquire);
    }

    /// Initialize the io_uring ring on first access. Idempotent.
    void lazy_init_ring() const;

    /** Create the io_uring ring.

        Called once the owning `io_context` has applied every option
        that feeds the ring's setup flags, so that a kernel that
        refuses the ring is reported from the `io_context`
        constructor rather than from the first operation submitted
        through it. Idempotent.

        @par Exception Safety
        Strong guarantee. A ring that cannot be created leaves no
        descriptor behind.

        @throws std::system_error If the ring, its wakeup eventfd, or
            the poll watching that eventfd could not be set up.
    */
    void init_ring() const
    {
        lazy_init_ring();
    }

    /// Wake the leader if it's blocked in `submit_and_wait_timeout`.
    /// Best-effort: the wakeup is suppressed if the leader has already
    /// been signalled and not yet acked.
    void interrupt_reactor() const noexcept;

    /** Wake a thread to run newly queued work.

        Called under `dispatch_mutex_`: the caller may be on another
        context's thread, and once the lock is released the work can
        run, finish and let this scheduler be destroyed.
    */
    void wake_one_locked() const noexcept;

    /** Submit `IORING_OP_ASYNC_CANCEL` targeting an in-flight op by its
        user_data pointer.

        The kernel delivers `-ECANCELED` on the target's CQE if it was
        still in flight; the op's completion handler then reports
        `operation_aborted`.  Best-effort: if the SQ is full after one
        flush attempt the function returns without cancelling (the op
        will complete normally on its own).

        @param target The in-flight op to cancel.
    */
    void submit_cancel_by_user_data(uring_op* target) noexcept;

    /** Cancel @p op by its user_data if the kernel may hold it.

        A cancel that cannot be queued yet is deferred, and queued
        ahead of the next operation's SQE.

        @pre `ring_mutex()` is held.

        @param op The operation to cancel.
    */
    void cancel_op_locked(uring_op* op) noexcept;

    /** Cancel @p op by its user_data from inside a completion handler.

        Never flushes: a flush that the kernel answers with `EBUSY`
        reaps completions, and doing that from inside the pass already
        reaping them would handle each one twice. A cancel that finds
        the queue full is deferred to the next submission.

        @pre `ring_mutex()` is held, as it is for every CQE handler.

        @param op The operation to cancel.
    */
    void cancel_op_reaping_locked(uring_op* op) noexcept;

    /** Cancel each of @p ops the kernel may hold.

        Only these operations are cancelled, never another object's
        operation on the same file.

        @param ops The operations to cancel.
    */
    void cancel_ops(std::initializer_list<uring_op*> ops) noexcept;

    /** Cancel an object's operations.

        @param cancel Called under the ring mutex; cancels the object's
            operations with @ref cancel_op_locked.
    */
    template<class Cancel>
    void cancel_ops(Cancel&& cancel) noexcept
    {
        {
            lock_type lock(ring_mutex_);
            cancel();
        }
        // After queuing: a leader woken first could re-enter its wait
        // before the cancel SQE exists, leaving it unsubmitted.
        interrupt_reactor();
    }

    /** Cancel an object's operations and flush every SQE naming `fd`.

        Once this returns no queued SQE refers to `fd` by number, so
        the caller may close it, or hand it to an owner who may. If the
        flush fails, this object's SQEs still queued are turned into
        no-ops and their operations complete as cancelled.

        @param fd The object's descriptor.
        @param cancel Called under the ring mutex; cancels the object's
            operations with @ref cancel_op_locked.
    */
    template<class Cancel>
    void flush_after_cancel(int fd, Cancel&& cancel) noexcept;

    /// @copydoc flush_after_cancel
    void
    flush_after_cancel(int fd, std::initializer_list<uring_op*> ops) noexcept
    {
        // An op clears sqe_set only once the kernel is done with its
        // entry, so with none set nothing names `fd`. Closing an idle
        // socket then skips the flush's kernel entries and the wake.
        bool armed = false;
        for (auto* op : ops)
            armed = armed || op->sqe_set.load(std::memory_order_acquire);
        if (!armed)
            return;

        flush_after_cancel(fd, [&]() noexcept {
            for (auto* op : ops)
                cancel_op_locked(op);
        });
    }

    /** Return a submission queue entry for a new operation.

        Deferred cancels are queued first: they name operations by
        address, and an operation armed later at the same address must
        not be what they reach. Flushes once if the queue is full.

        @pre `ring_mutex()` is held.

        @return The entry, or null if the queue stays full or a
            deferred cancel still cannot be queued.
    */
    ::io_uring_sqe* acquire_sqe() noexcept;

    /** Queue an already-counted op while the caller holds dispatch_mutex_.

        Does NOT increment `outstanding_work_`. Use for synchronous
        completion paths (e.g. SQE backpressure) where the caller called
        `work_started()` and already holds the dispatch lock.

        @pre `dispatch_mutex_` must be locked by the calling thread.
    */
    void push_completed_locked(scheduler_op* op) const noexcept
    {
        completed_ops_.push(op);
        // A run thread finds the op on its next pass; any other caller
        // must wake one, or it waits for the nearest timer.
        if (!running_in_this_thread())
            wake_one_locked();
    }

    void configure_threading(threading_config cfg) noexcept override
    {
        scheduler_locking_disabled_ = !cfg.scheduler_locking;
        reactor_io_locking_         = cfg.reactor_io_locking;
        one_thread_                 = cfg.one_thread;
        dispatch_mutex_.set_enabled(cfg.scheduler_locking);
        ring_mutex_.set_enabled(cfg.reactor_io_locking);
        cond_.set_enabled(cfg.scheduler_locking);
    }

    /// Configure the per-handler inline speculative completion budget.
    void configure_inline_budget(unsigned max) noexcept
    {
        inline_budget_max_ = static_cast<int>(max);
    }

    int inline_budget_max() const noexcept
    {
        return inline_budget_max_;
    }

    /** Configure SQPOLL parameters.

        Must be called before the ring is created — the values are
        cached and read when it is. No-op if `enable` is false (the
        default).

        @param enable    Set IORING_SETUP_SQPOLL on ring init.
        @param idle_ms   sq_thread_idle in milliseconds; 0 = kernel
                         default (1ms).
        @param cpu       Pin the polling thread to this CPU; -1 to
                         not pin.
    */
    void configure_sqpoll(bool enable, unsigned idle_ms, int cpu) noexcept
    {
        enable_sqpoll_     = enable;
        sq_thread_idle_ms_ = idle_ms;
        sq_thread_cpu_     = cpu;
    }

    /// Return true when per-object I/O state needs locking.
    bool io_locking_enabled() const noexcept
    {
        return reactor_io_locking_;
    }

    /// Return true when scheduler locking is disabled (fully-lockless tier).
    bool scheduler_locking_disabled() const noexcept override
    {
        return scheduler_locking_disabled_;
    }

private:
    void on_timer_service_attached(timer_service& svc) override;

    /// Destroy every queued operation without running it.
    void destroy_queued(lock_type& lock) noexcept;

    // ring_ + wakeup_eventfd_ are mutable so lazy_init_ring() (called
    // from const init_ring()) can populate them.
    mutable struct ::io_uring ring_{};
    mutable int wakeup_eventfd_      = -1;
    bool scheduler_locking_disabled_ = false;
    bool reactor_io_locking_         = true;
    bool one_thread_                 = false;
    bool enable_sqpoll_              = false;
    unsigned sq_thread_idle_ms_      = 0;
    int sq_thread_cpu_               = -1;
    int inline_budget_max_           = 16;
    int cancel_sentinel_             = 0;
    int signal_pipe_read_fd_         = -1;
    int signal_pipe_sentinel_        = 0;

    // ring_inited_ goes true once the ring exists. The init is deferred
    // from the constructor so configure_threading() and configure_sqpoll()
    // can take effect before io_uring_queue_init_params chooses flags.
    mutable std::once_flag ring_init_once_;
    mutable std::atomic<bool> ring_inited_{false};

    // ring_mutex_ protects every userspace touch of ring_ (SQ tail,
    // CQ head): get_sqe / submit / wait_cqe_timeout /
    // for_each_cqe / cq_advance.
    //
    // process_completions runs under ring_mutex_ and briefly takes
    // dispatch_mutex_ to splice into completed_ops_.
    alignas(64) mutable mutex_type ring_mutex_{true};
    bool shutting_down_ = false; // guarded by ring_mutex_

    // A multishot poll that could not be re-armed; retried on the next
    // completion pass so cross-thread wakeups and signals are not lost
    // for good. Guarded by ring_mutex_.
    bool wakeup_poll_lost_ = false;
    bool signal_poll_lost_ = false;
    // Guarded by ring_mutex_. True while run_task() is in Phase 2
    // (io_uring_wait_cqe_timeout without ring_mutex_), preventing
    // follower submit_sqes_op from advancing ring_.cq.khead concurrently.
    bool waiting_cqe_ = false;
    /// True between the first submitter of a batch posting `submit_op_`
    /// and the dispatched op clearing the flag inside its handler.
    /// Written only while holding `ring_mutex_`.
    mutable std::atomic<bool> submit_op_posted_{false};
    std::atomic<bool> has_deferred_cancels_{false};
    std::vector<uring_op*> deferred_cancels_; // guarded by ring_mutex_

    // dispatch_mutex_ protects completed_ops_, cond_, idle_waiters_,
    // task_running_, and task_interrupted_.
    alignas(64) mutable mutex_type dispatch_mutex_{true};
    mutable event_type cond_{true};
    mutable capy::work_queue completed_ops_;
    mutable std::size_t idle_waiters_ = 0;
    // True while a thread holds task_op_ and runs a ring pass.
    // Protected by dispatch_mutex_.
    mutable bool task_running_     = false;
    mutable bool task_interrupted_ = false;

    // Hold hot atomic counters on distinct cache lines to prevent
    // false sharing across threads updating different counters.
    alignas(64) mutable std::atomic<std::int64_t> outstanding_work_{0};

    // Count of io_uring SQEs in flight whose completion must be reaped.
    // Excludes the wakeup-eventfd and signal-pipe polls.
    alignas(64) mutable std::atomic<std::int64_t> uring_inflight_{0};
    mutable std::atomic<int> runners_{0};
    mutable std::atomic<bool> blocking_wait_{false};
    std::atomic<bool> stopped_{false};

    /// io_uring_submit, retried while a signal or a full completion
    /// queue delays it. @pre ring_mutex_ is held.
    int submit_retrying() noexcept;

    // Submit as submit_retrying() does, and under SQPOLL also wait for
    // the kernel thread to take every queued entry: an SQE names its
    // file by number until it is issued, so the number must stay open
    // until then.
    int submit_issued() noexcept;

    /// Queue a cancel of @p op by user_data; return false if the SQ
    /// stays full. @pre ring_mutex_ is held.
    bool queue_cancel_locked(uring_op* op) noexcept;

    /// Fill @p sqe with a cancel of @p target. @pre ring_mutex_ is held.
    void prep_cancel_locked(io_uring_sqe* sqe, uring_op* target) noexcept;

    /// Remember @p op for the next submission. @pre ring_mutex_ is held.
    void defer_cancel_locked(uring_op* op) noexcept;

    /// Queue the deferred cancels; return false if one still cannot
    /// be. @pre ring_mutex_ is held.
    bool queue_deferred_cancels() noexcept;

    /// Turn every SQE on @p fd the kernel has not taken into a no-op,
    /// completing its operation as cancelled. @pre ring_mutex_ is held.
    void neutralize_pending_locked(int fd) noexcept;

    /// Dispatch-context op that drains the signal self-pipe and delivers each
    /// pending signal. Enqueued (once at a time, guarded by queued_) from
    /// process_completions when the poll CQE fires. Scheduler-owned; destroy()
    /// is a no-op.
    struct signal_drain_op final : scheduler_op
    {
        std::atomic<bool> queued_{false};

        void operator()() override
        {
            // Clear before draining so a signal that arrives mid-drain re-arms
            // the op via a fresh CQE rather than being lost.
            queued_.store(false, std::memory_order_release);
            posix_signal_detail::drain_signal_pipe();
        }

        void destroy() override {}
    };
    mutable signal_drain_op signal_drain_op_;

    /// Flushes the SQ ring and drains CQEs in one mutex-held pass.
    /// One instance covers a whole batch; subsequent SQEs in the same
    /// batch skip the post, amortising syscall cost across the batch.
    struct submit_sqes_op final : scheduler_op
    {
        uring_scheduler* sched_ = nullptr;

        submit_sqes_op() noexcept : scheduler_op(&do_handler) {}

        // do_one dispatches through operator(); do_handler alone
        // serves only the destroy path.
        void operator()() override
        {
            do_handler(sched_, this, 0, 0);
        }

        static void do_handler(
            void* owner,
            scheduler_op* base,
            std::uint32_t /*bytes*/,
            std::uint32_t /*error*/) noexcept;
    };

    /// Single embedded `submit_sqes_op` instance, owned by the scheduler.
    mutable submit_sqes_op submit_op_;

    /// Sentinel op that triggers a ring pass when dequeued.
    struct task_op final : scheduler_op
    {
        // LCOV_EXCL_START: the sentinel is intercepted by pointer
        // identity; its virtuals exist for vtable completeness.
        void operator()() override {}
        void destroy() override {}
        // LCOV_EXCL_STOP
    };

    // Exactly one instance circulates through completed_ops_, so the
    // ring is entered once per pass over the queue rather than once
    // per handler.
    mutable task_op task_op_;

    struct work_cleanup
    {
        uring_scheduler* sched;
        lock_type* lock;
        uring_scheduler_frame& frame;
        ~work_cleanup();
    };

    void adopt_enclosing_work(uring_scheduler_frame const& frame) noexcept;
    void flush_task_work(uring_scheduler_frame& frame) noexcept;

    std::size_t
    do_one(lock_type& lock, long timeout_us, uring_scheduler_frame& frame);

    /** Reap the ring once, then expire due timers.

        A zero timeout only peeks the completion queue, which needs no
        kernel entry unless the kernel holds completions back.

        @throws std::system_error If the kernel wait fails.
    */
    void run_task(long timeout_us);

    void process_completions();
    void drain_wakeup_eventfd() const noexcept;
    bool prep_multishot_poll(int fd, void* data) noexcept;
    void lazy_init_ring_unlocked() const;
};

inline uring_scheduler::uring_scheduler(
    capy::execution_context&, int /*concurrency_hint*/)
{
    // sched_ cannot be set in the member initialiser — `this` is not
    // available there.
    submit_op_.sched_ = this;
    mark_internal(submit_op_);
    mark_internal(signal_drain_op_);
    completed_ops_.push(&task_op_);

    // Ring init is deferred so the options the io_context applies
    // after this constructor — the locking tier and SQPOLL — can feed
    // the flags io_uring_queue_init_params is given. The io_context
    // calls init_ring() once they are in place; the lazy_init_ring()
    // calls scattered through the op paths only matter for a
    // scheduler used without one.
}

inline uring_scheduler::~uring_scheduler()
{
    // Services give up their work in shutdown(), but anything posted
    // after the drain, such as from a destructor, is still destroyed.
    {
        lock_type lock(dispatch_mutex_);
        destroy_queued(lock);
    }
    if (ring_inited_.load(std::memory_order_acquire))
    {
        // Ring teardown can still run a doomed pipe write as task
        // work; absorb the SIGPIPE it would raise.
        scoped_sigpipe_block no_sigpipe;
        if (wakeup_eventfd_ >= 0)
            ::close(wakeup_eventfd_);
        ::io_uring_queue_exit(&ring_);
    }
}

inline void
uring_scheduler::lazy_init_ring() const
{
    if (ring_inited_.load(std::memory_order_acquire))
        return;
    std::call_once(ring_init_once_, [this] { lazy_init_ring_unlocked(); });
}

inline void
uring_scheduler::lazy_init_ring_unlocked() const
{
    // No flags bind the ring to one thread, even in the lockless tiers,
    // so a context may be made, run and destroyed on different threads,
    // and its teardown can always drain the ring.
    io_uring_params params{};

    if (enable_sqpoll_)
    {
        // SQPOLL forks a kernel thread that busy-polls the SQ ring;
        // submission becomes a userspace-only memory store. Idle
        // timeout 0 means kernel default (1ms); we only forward when
        // explicitly set so the kernel default is preserved.
        params.flags |= IORING_SETUP_SQPOLL;
        if (sq_thread_idle_ms_ != 0)
            params.sq_thread_idle = sq_thread_idle_ms_;
        if (sq_thread_cpu_ >= 0)
        {
            params.flags |= IORING_SETUP_SQ_AFF;
            params.sq_thread_cpu = static_cast<__u32>(sq_thread_cpu_);
        }
    }

    // SUBMIT_ALL keeps a batch going past an entry the kernel rejects,
    // so a cancel queued behind it is still issued.
    //
    // The kernel finishes a socket completion on the thread that
    // submitted its entry, and a batch submit makes one thread the
    // submitter for its peers' entries too. Without COOP_TASKRUN the
    // kernel interrupts that thread for each completion while it runs
    // handlers; with it, the work waits for the thread's next kernel
    // entry, and a sleeping thread is still woken. TASKRUN_FLAG marks
    // that waiting work in the ring, so a pass that only peeks still
    // enters the kernel to finish it rather than missing completions
    // while handlers keep the thread in user space. SQPOLL rings already
    // work that way and refuse both flags.
    //
    // Kernels that predate a flag refuse it. The two TASKRUN flags are
    // the newer, so they are dropped first.
    io_uring_params const base = params;
    unsigned const coop        = enable_sqpoll_
        ? 0u
        : IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
    params.flags |= IORING_SETUP_SUBMIT_ALL | coop;
    int rc = ::io_uring_queue_init_params(256, &ring_, &params);
    if (rc == -EINVAL && coop != 0)
    {
        params = base;
        params.flags |= IORING_SETUP_SUBMIT_ALL;
        rc = ::io_uring_queue_init_params(256, &ring_, &params);
    }
    if (rc == -EINVAL)
    {
        params = base;
        rc     = ::io_uring_queue_init_params(256, &ring_, &params);
    }
    if (rc < 0)
        detail::throw_system_error(make_err(-rc), "io_uring_queue_init_params");

    wakeup_eventfd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_eventfd_ < 0)
    {
        int errn = errno;
        ::io_uring_queue_exit(&ring_);
        detail::throw_system_error(make_err(errn), "eventfd");
    }

    // Register a one-shot poll on the wake eventfd. user_data nullptr
    // is the sentinel recognized by process_completions, which calls
    // drain_wakeup_eventfd() to consume the eventfd byte AND re-arm
    // the poll. Plan 5a switched away from IORING_POLL_MULTISHOT
    // because multishot ops can silently terminate (e.g. under CQ
    // pressure), and we don't observe the termination — leaving the
    // wake mechanism dead and the leader stuck in kernel wait. One-
    // shot rearm-on-fire is fail-fast: every wake event is paired
    // with an explicit rearm, so a missed rearm would manifest
    // immediately as the next wake being lost (test-visible).
    ::io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe)
    {
        ::close(wakeup_eventfd_);
        wakeup_eventfd_ = -1;
        ::io_uring_queue_exit(&ring_);
        detail::throw_system_error(
            make_err(ENOSPC), "io_uring_get_sqe (wakeup)");
    }
    // Multishot poll: fires a CQE on each eventfd POLLIN without
    // consuming the SQE. Avoids the re-arm hazard of one-shot poll
    // (where drain_wakeup_eventfd's get_sqe could return null on a
    // full SQ, leaving no SQE to detect future wakes).
    ::io_uring_prep_poll_multishot(sqe, wakeup_eventfd_, POLLIN);
    ::io_uring_sqe_set_data(sqe, nullptr);
    int submit_rc = ::io_uring_submit(&ring_);
    if (submit_rc < 0)
    {
        ::close(wakeup_eventfd_);
        wakeup_eventfd_ = -1;
        ::io_uring_queue_exit(&ring_);
        detail::throw_system_error(
            make_err(-submit_rc), "io_uring_submit (wakeup)");
    }

    ring_inited_.store(true, std::memory_order_release);
}

inline void
uring_scheduler::shutdown()
{
    stopped_.store(true, std::memory_order_release);

    // Cancel every request still in the kernel and wait for each to
    // come back: the services free their impls next, and an op still
    // armed would write into freed memory. One cancel-any covers ops
    // whose own service-side cancel could not be queued. The kernel
    // answers every cancel, so once it is submitted the wait ends; a
    // ring that will not take it leaves nothing that could end a wait.
    // A signal or a full completion queue only delays either step.
    if (ring_inited_.load(std::memory_order_acquire))
    {
        lock_type ring_lock(ring_mutex_);
        shutting_down_ = true;

        if (has_deferred_cancels_.load(std::memory_order_acquire))
            queue_deferred_cancels();

        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
        if (!sqe)
        {
            submit_issued();
            sqe = ::io_uring_get_sqe(&ring_);
        }
        if (sqe)
        {
            ::io_uring_prep_cancel64(
                sqe, 0, IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL);
            ::io_uring_sqe_set_data(sqe, &cancel_sentinel_);
            inflight_inc();
        }
        int const submitted = sqe ? submit_retrying() : -EINVAL;
        while (submitted >= 0 &&
               uring_inflight_.load(std::memory_order_acquire) > 0)
        {
            ::io_uring_cqe* cqe = nullptr;
            int const rc = ::io_uring_wait_cqe_timeout(&ring_, &cqe, nullptr);
            if (rc == -EINTR || rc == -EAGAIN || rc == -ETIME)
                continue;
            if (rc == -EBUSY)
            {
                process_completions();
                continue;
            }
            if (rc != 0)
                break;
            process_completions();
        }

        deferred_cancels_.clear();
        has_deferred_cancels_.store(false, std::memory_order_release);
    }

    wait_cancels_posting();

    // Drain posted ops, including the completions reaped above,
    // calling destroy() on each so embedded handles (coroutine frames,
    // error_code outputs) get torn down rather than leaked. Mirrors
    // reactor_scheduler::shutdown_drain.
    lock_type lock(dispatch_mutex_);
    destroy_queued(lock);
    cond_.notify_all();
}

inline void
uring_scheduler::destroy_queued(lock_type& lock) noexcept
{
    while (auto item = completed_ops_.pop())
    {
        if (item.target() == &task_op_)
        {
            std::ignore = item.release();
            continue;
        }
        lock.unlock();
        item.reset();
        lock.lock();
    }
}

inline void
uring_scheduler::stop()
{
    // All under the lock: releasing the last work on another thread
    // gets here, and a run thread that sees stopped_ may return and
    // let this scheduler be destroyed.
    lock_type lock(dispatch_mutex_);
    stopped_.store(true, std::memory_order_release);
    if (idle_waiters_ > 0)
        cond_.notify_all();
    // Force-wake unconditionally — bypass task_interrupted_ coalescing
    // so a leader entering or blocked in wait_cqe_timeout always wakes.
    if (ring_inited_.load(std::memory_order_acquire))
    {
        std::uint64_t v         = 1;
        [[maybe_unused]] auto r = ::write(wakeup_eventfd_, &v, sizeof(v));
    }
}

inline bool
uring_scheduler::stopped() const noexcept
{
    return stopped_.load(std::memory_order_acquire);
}

inline void
uring_scheduler::restart()
{
    stopped_.store(false, std::memory_order_release);
}

inline void
uring_scheduler::work_started() noexcept
{
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
}

inline void
uring_scheduler::work_finished() noexcept
{
    if (outstanding_work_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        stop();
}

inline void
uring_scheduler::interrupt_reactor() const noexcept
{
    if (!ring_inited_.load(std::memory_order_acquire))
        return;

    // Only the unsafe tier forbids cross-thread post(); there the caller
    // is the run thread itself, which is not in a kernel wait. Under
    // unsafe_io a pool thread (the resolver) may post, and the eventfd
    // write leaves the single ring submitter untouched.
    if (scheduler_locking_disabled_)
        return;

    // Under unsafe_io a single thread runs the ring; when that thread is
    // the caller it is not in a kernel wait.
    if (!reactor_io_locking_ && running_scheduler == this)
        return;

    std::uint64_t v = 1;
    std::ignore     = ::write(wakeup_eventfd_, &v, sizeof(v));
}

inline void
uring_scheduler::on_timer_service_attached(timer_service& svc)
{
    svc.set_on_earliest_changed(timer_service::callback(this, [](void* p) {
        auto* self = static_cast<uring_scheduler*>(p);
#if BOOST_COROSIO_TSAN
        self->interrupt_reactor();
#else
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (self->blocking_wait_.load(std::memory_order_seq_cst))
            self->interrupt_reactor();
#endif
    }));
}

inline void
uring_scheduler::drain_wakeup_eventfd() const noexcept
{
    std::uint64_t v;
    std::ignore = ::read(wakeup_eventfd_, &v, sizeof(v));

    // Multishot poll never needs re-arming. The poll-add was queued
    // once at lazy_init_ring with IORING_POLL_ADD_MULTI; each eventfd
    // POLLIN produces a CQE without consuming the SQE.
}

inline bool
uring_scheduler::prep_multishot_poll(int fd, void* data) noexcept
{
    // Prepare a multishot POLLIN SQE on `fd` tagged with `data`. Caller holds
    // ring_mutex_ and flushes separately (re-arm sites ride the batch submit;
    // register/init submit explicitly). Returns false when no SQE could be
    // had after one flush, so a caller that has someone to report to does
    // not mistake the submit of an empty queue for an armed poll. Shared by
    // the wakeup-eventfd and signal self-pipe multishot polls.
    ::io_uring_sqe* sqe = acquire_sqe();
    if (!sqe)
        return false;
    ::io_uring_prep_poll_multishot(sqe, fd, POLLIN);
    ::io_uring_sqe_set_data(sqe, data);
    return true;
}

inline std::error_code
uring_scheduler::register_signal_reader(int read_fd)
{
    // Called once per service from add_signal(), holding neither the
    // signal_state mutex nor the service mutex (see the call site). Submit a
    // multishot POLL on the pipe read end; its CQE (tagged with
    // &signal_pipe_sentinel_) is recognised in process_completions. The actual
    // drain+deliver is deferred to dispatch context, so the only lock taken
    // here is ring_mutex_ with no outer lock held, hence no lock-order
    // inversion with the reactor drain path.
    signal_pipe_read_fd_ = read_fd;

    lock_type lock(ring_mutex_);
    // EAGAIN, not ENOBUFS: an exhausted submission queue reports the
    // same retryable code wherever it is hit, and the next add() is
    // the retry.
    if (!prep_multishot_poll(read_fd, &signal_pipe_sentinel_))
        return make_err(EAGAIN);
    int rc = ::io_uring_submit(&ring_);
    if (rc < 0)
        return make_err(-rc);
    return {};
}

struct uring_scheduler_frame
{
    uring_scheduler const* sched;
    uring_scheduler_frame* prev;
    capy::work_queue private_queue;
    std::int64_t private_outstanding_work;
    int inline_budget;
    int inline_budget_max;

    uring_scheduler_frame(
        uring_scheduler const* s,
        uring_scheduler_frame* p,
        int max_budget) noexcept
        : sched(s)
        , prev(p)
        , private_outstanding_work(0)
        , inline_budget(0)
        , inline_budget_max(max_budget)
    {
    }
};

BOOST_COROSIO_SYMBOL_VISIBLE inline thread_local uring_scheduler_frame*
    tl_running_scheduler_frame_ = nullptr;

inline uring_scheduler_frame*
uring_find_frame(uring_scheduler const* self) noexcept
{
    for (auto* f = tl_running_scheduler_frame_; f != nullptr; f = f->prev)
    {
        if (f->sched == self)
            return f;
    }
    return nullptr;
}

struct uring_run_guard
{
    uring_scheduler_frame frame_;
    running_scheduler_guard running_;

    explicit uring_run_guard(uring_scheduler const* self) noexcept
        : frame_(self, tl_running_scheduler_frame_, self->inline_budget_max())
        , running_(self)
    {
        tl_running_scheduler_frame_ = &frame_;
        self->runner_entered();
    }

    ~uring_run_guard() noexcept
    {
        frame_.sched->runner_exited();
        tl_running_scheduler_frame_ = frame_.prev;
    }
};

inline void
uring_scheduler::work_started_for_io() noexcept
{
    if (one_thread_)
    {
        if (auto* f = uring_find_frame(this))
        {
            ++f->private_outstanding_work;
            return;
        }
    }
    work_started();
}

inline void
uring_scheduler::post_deferred(scheduler_op* op) const noexcept
{
    if (auto* f = uring_find_frame(this))
    {
        f->private_queue.push(op);
        return;
    }
    lock_type lock(dispatch_mutex_);
    push_completed_locked(op);
}

inline void
uring_scheduler::post(std::coroutine_handle<> h) const
{
    struct post_handler final : scheduler_op
    {
        std::coroutine_handle<> h_;
        explicit post_handler(std::coroutine_handle<> h) noexcept : h_(h) {}

        void operator()() override
        {
            auto saved = h_;
            delete this;
            saved.resume();
        }

        void destroy() override
        {
            // A bare handle carries no owner to unwind from: it is
            // destroyed directly.
            auto saved = h_;
            delete this;
            if (saved)
                saved.destroy();
        }
    };

    auto* op = new post_handler(h);
    if (auto* f = uring_find_frame(this))
    {
        ++f->private_outstanding_work;
        f->private_queue.push(op);
        return;
    }
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
    {
        lock_type lock(dispatch_mutex_);
        completed_ops_.push(op);
        wake_one_locked();
    }
}

inline void
uring_scheduler::post(scheduler_op* op) const
{
    if (auto* f = uring_find_frame(this))
    {
        ++f->private_outstanding_work;
        f->private_queue.push(op);
        return;
    }
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
    {
        lock_type lock(dispatch_mutex_);
        completed_ops_.push(op);
        wake_one_locked();
    }
}

inline void
uring_scheduler::post(capy::work_item&& w) const
{
    if (auto* f = uring_find_frame(this))
    {
        ++f->private_outstanding_work;
        f->private_queue.push(std::move(w));
        return;
    }
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
    {
        lock_type lock(dispatch_mutex_);
        completed_ops_.push(std::move(w));
        wake_one_locked();
    }
}

inline void
uring_scheduler::wake_one_locked() const noexcept
{
    if (idle_waiters_ > 0)
    {
        cond_.notify_one();
    }
    else if (task_running_ && !task_interrupted_)
    {
        task_interrupted_ = true;
        interrupt_reactor();
    }
}

inline bool
uring_scheduler::running_in_this_thread() const noexcept
{
    return uring_find_frame(this) != nullptr;
}

inline void
uring_scheduler::reset_inline_budget() const noexcept
{
    if (auto* f = uring_find_frame(this))
        f->inline_budget = f->inline_budget_max;
}

inline bool
uring_scheduler::try_consume_inline_budget() const noexcept
{
    if (inline_budget_max_ == 0)
        return false;
    if (auto* f = uring_find_frame(this))
    {
        if (f->inline_budget > 0)
        {
            --f->inline_budget;
            return true;
        }
    }
    return false;
}

inline void
uring_scheduler::adopt_enclosing_work(
    uring_scheduler_frame const& frame) noexcept
{
    for (auto* c = frame.prev; c != nullptr; c = c->prev)
    {
        if (c->sched != this)
            continue;
        if (c->private_outstanding_work > 0)
        {
            outstanding_work_.fetch_add(
                c->private_outstanding_work, std::memory_order_relaxed);
            c->private_outstanding_work = 0;
        }
        completed_ops_.splice(c->private_queue);
        return;
    }
}

inline void
uring_scheduler::flush_task_work(uring_scheduler_frame& frame) noexcept
{
    if (frame.private_outstanding_work > 0)
    {
        outstanding_work_.fetch_add(
            frame.private_outstanding_work, std::memory_order_relaxed);
        frame.private_outstanding_work = 0;
    }
    if (!frame.private_queue.empty())
        completed_ops_.splice(frame.private_queue);
}

inline uring_scheduler::work_cleanup::~work_cleanup()
{
    std::int64_t const produced = frame.private_outstanding_work;
    if (produced == 0 && frame.private_queue.empty())
    {
        sched->work_finished();
        return;
    }

    if (!frame.private_queue.empty())
    {
        lock->lock();
        sched->completed_ops_.splice(frame.private_queue);
        if (!sched->one_thread_)
            sched->wake_one_locked();
    }

    frame.private_outstanding_work = 0;
    if (produced > 1)
    {
        sched->outstanding_work_.fetch_add(
            produced - 1, std::memory_order_relaxed);
    }
    else if (produced == 0)
    {
        if (lock->owns_lock())
            lock->unlock();
        sched->work_finished();
    }
}

inline std::size_t
uring_scheduler::run()
{
    lazy_init_ring();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    uring_run_guard guard(this);
    lock_type lock(dispatch_mutex_);
    adopt_enclosing_work(guard.frame_);
    std::size_t n = 0;
    for (;;)
    {
        if (!lock.owns_lock())
            lock.lock();
        std::size_t r = do_one(lock, -1, guard.frame_);
        if (r)
        {
            if (n != (std::numeric_limits<std::size_t>::max)())
                ++n;
            continue;
        }
        if (outstanding_work_.load(std::memory_order_acquire) == 0 ||
            stopped_.load(std::memory_order_acquire))
            break;
    }
    return n;
}

inline std::size_t
uring_scheduler::run_one()
{
    lazy_init_ring();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }
    uring_run_guard guard(this);
    lock_type lock(dispatch_mutex_);
    adopt_enclosing_work(guard.frame_);
    return do_one(lock, -1, guard.frame_);
}

inline std::size_t
uring_scheduler::wait_one(long usec)
{
    lazy_init_ring();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }
    uring_run_guard guard(this);
    lock_type lock(dispatch_mutex_);
    adopt_enclosing_work(guard.frame_);
    return do_one(lock, usec, guard.frame_);
}

inline std::size_t
uring_scheduler::poll()
{
    lazy_init_ring();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }
    uring_run_guard guard(this);
    lock_type lock(dispatch_mutex_);
    adopt_enclosing_work(guard.frame_);
    std::size_t n = 0;
    for (;;)
    {
        if (!lock.owns_lock())
            lock.lock();
        if (!do_one(lock, 0, guard.frame_))
            break;
        if (n != (std::numeric_limits<std::size_t>::max)())
            ++n;
    }
    return n;
}

inline std::size_t
uring_scheduler::poll_one()
{
    lazy_init_ring();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }
    uring_run_guard guard(this);
    lock_type lock(dispatch_mutex_);
    adopt_enclosing_work(guard.frame_);
    return do_one(lock, 0, guard.frame_);
}

inline std::size_t
uring_scheduler::do_one(
    lock_type& lock, long timeout_us, uring_scheduler_frame& frame)
{
    for (;;)
    {
        if (stopped_.load(std::memory_order_acquire))
            return 0;

        auto item = completed_ops_.pop();

        if (item.target() == &task_op_)
        {
            std::ignore             = item.release();
            bool const more_handlers = !completed_ops_.empty();

            if (!more_handlers &&
                outstanding_work_.load(std::memory_order_acquire) == 0)
            {
                completed_ops_.push(&task_op_);
                return 0;
            }

            // A peer takes the queued handlers while this thread is in
            // the ring.
            if (more_handlers && idle_waiters_ > 0)
                cond_.notify_one();
            long const task_timeout_us = more_handlers ? 0 : timeout_us;
            task_interrupted_          = task_timeout_us == 0;
            task_running_              = true;
            lock.unlock();

            try
            {
                // Queued handlers must not wait behind a kernel block.
                run_task(task_timeout_us);
            }
            catch (...)
            {
                // Restore state so followers don't wait for a leader
                // that never returns.
                lock.lock();
                flush_task_work(frame);
                task_running_ = false;
                completed_ops_.push(&task_op_);
                if (idle_waiters_ > 0)
                    cond_.notify_all();
                throw;
            }

            lock.lock();
            flush_task_work(frame);
            task_running_     = false;
            bool const reaped = !completed_ops_.empty();
            completed_ops_.push(&task_op_);

            // A bounded call blocks at most once, then finishes as a poll
            // does. When more_handlers was true, run_task only polled
            // (passed 0), so preserve timeout_us for the real wait.
            if (!more_handlers && timeout_us > 0)
                timeout_us = 0;
            // A poll ends once a pass reaps nothing; a peer waiting
            // meanwhile is woken to take the sentinel.
            if (timeout_us == 0 && !reaped)
            {
                if (idle_waiters_ > 0)
                    cond_.notify_one();
                return 0;
            }
            continue;
        }

        if (item && item.target()->resume == &do_internal_work_resume)
        {
            // Hand off any remaining queued work to a follower so we
            // dispatch in parallel.
            if (!one_thread_ && !completed_ops_.empty())
                wake_one_locked();
            lock.unlock();
            {
                work_cleanup on_exit{this, &lock, frame};
                auto* op = static_cast<scheduler_op*>(item.release());
                (*op)();
            }
            if (!lock.owns_lock())
                lock.lock();
            continue;
        }

        if (item)
        {
            // Hand off any remaining queued work to a follower so we
            // dispatch in parallel.
            if (!one_thread_ && !completed_ops_.empty())
                wake_one_locked();
            lock.unlock();
            // Speculative follow-ups in the handler share this budget.
            frame.inline_budget = frame.inline_budget_max;
            // A handler that throws has still consumed its work.
            work_cleanup on_exit{this, &lock, frame};
            item.resume();
            return 1;
        }

        if (outstanding_work_.load(std::memory_order_acquire) == 0)
            return 0;

        // LCOV_EXCL_START: follower path — entered only when another
        // thread holds the sentinel at the instant this thread finds
        // the queue empty.
        if (timeout_us == 0)
            return 0;
        struct waiter_guard
        {
            std::size_t& count;
            explicit waiter_guard(std::size_t& n) noexcept : count(n)
            {
                ++count;
            }
            ~waiter_guard() noexcept
            {
                --count;
            }
        } waiting{idle_waiters_};
        if (timeout_us < 0)
        {
            cond_.wait(lock);
        }
        else
        {
            cond_.wait_for(lock, std::chrono::microseconds(timeout_us));
            // wait_one blocks once, so its caller can check its deadline.
            timeout_us = 0;
        }
        // LCOV_EXCL_STOP
    }
}

inline void
uring_scheduler::run_task(long timeout_us)
{
    if (timeout_us == 0)
    {
        lock_type ring_lock(ring_mutex_);
        if (has_deferred_cancels_.load(std::memory_order_acquire))
            queue_deferred_cancels();
        // A queued submit_op_ flushes its batch; anything else in the
        // SQ (cancels, poll re-arms) would otherwise wait for the
        // queue to drain.
        if (!submit_op_posted_.load(std::memory_order_relaxed) &&
            ::io_uring_sq_ready(&ring_) != 0)
            ::io_uring_submit_and_get_events(&ring_);
        else
        {
            ::io_uring_cqe* cqe = nullptr;
            std::ignore         = ::io_uring_peek_batch_cqe(&ring_, &cqe, 1);
        }
        process_completions();
    }
    else
    {
        blocking_wait_.store(true, std::memory_order_seq_cst);
        struct clear_blocking_wait
        {
            std::atomic<bool>& flag;
            ~clear_blocking_wait() noexcept
            {
                flag.store(false, std::memory_order_relaxed);
            }
        } on_block_exit{blocking_wait_};
#if !BOOST_COROSIO_TSAN
        std::atomic_thread_fence(std::memory_order_seq_cst);
#endif

        auto* tsvc = timers();
        __kernel_timespec ts{};
        __kernel_timespec* ts_ptr = nullptr;
        auto next_expiry =
            tsvc ? tsvc->nearest_expiry() : timer_service::time_point::max();
        auto now = std::chrono::steady_clock::now();

        if (next_expiry != timer_service::time_point::max())
        {
            // Timers expire after the wait, so a past deadline can be as
            // early as time_point::min(), where the subtraction overflows.
            std::chrono::nanoseconds::rep delta_ns = 0;
            if (next_expiry > now)
                delta_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               next_expiry - now)
                               .count();
            if (timeout_us > 0 && timeout_us < delta_ns / 1000)
                delta_ns = static_cast<decltype(delta_ns)>(timeout_us) * 1000;
            else if (timeout_us < 0 && delta_ns > 1'000'000'000)
                delta_ns = 1'000'000'000;
            ts.tv_sec  = delta_ns / 1'000'000'000;
            ts.tv_nsec = delta_ns % 1'000'000'000;
            ts_ptr     = &ts;
        }
        else if (timeout_us > 0)
        {
            ts.tv_sec  = timeout_us / 1'000'000;
            ts.tv_nsec = (timeout_us % 1'000'000) * 1000;
            ts_ptr     = &ts;
        }
        else
        {
            // run() with no pending timers: cap the kernel wait at 1s
            // so the leader periodically re-checks state. Defense in
            // depth against a lost wakeup (e.g. multishot poll on the
            // wakeup eventfd terminates and the re-arm SQE doesn't
            // reach the kernel in time). Worst case: one extra
            // wake-up per io_context per second when truly idle.
            ts.tv_sec  = 1;
            ts.tv_nsec = 0;
            ts_ptr     = &ts;
        }

        // Three-phase kernel wait, matching Boost.Asio's
        // io_uring_service::run pattern. ring_mutex_ is held briefly
        // to push pending SQEs and to drain CQEs, but NOT during
        // the blocking io_uring_wait_cqe_timeout. Cross-thread
        // submitters (uring_submit_op, cancel paths) can take
        // ring_mutex_ during the wait and prep new SQEs without
        // blocking on the leader; their wake eventfd write fires the
        // multishot poll and returns the leader from wait_cqe_timeout
        // promptly.
        //
        // Phase 1 — submit any pending SQEs to the kernel.
        {
            lock_type ring_lock(ring_mutex_);
            if (has_deferred_cancels_.load(std::memory_order_acquire))
                queue_deferred_cancels();
            ::io_uring_submit(&ring_);
            if (stopped_.load(std::memory_order_acquire))
                return;
            waiting_cqe_ = true;
        }

        // Phase 2 — wait for at least one CQE without holding the
        // mutex. wait_cqe_timeout only peeks the CQ ring;
        // head advancement happens under the mutex in
        // process_completions below.
        ::io_uring_cqe* cqe = nullptr;
        int rc              = ::io_uring_wait_cqe_timeout(&ring_, &cqe, ts_ptr);

        // Phase 3 — drain CQEs under the mutex.
        // EBUSY: the CQ is full, so the kernel cannot flush overflowed
        // completions into it. Reaping makes room, so drain and wait
        // again.
        bool const transient = rc == -ETIME || rc == -EINTR || rc == -EBUSY;
        {
            lock_type ring_lock(ring_mutex_);
            waiting_cqe_ = false;
            if (rc == 0 || transient)
                process_completions();
        }

        if (rc < 0 && !transient)
            detail::throw_system_error(
                make_err(-rc), "io_uring_wait_cqe_timeout");
    }

    if (auto* tsvc = timers(); tsvc && !tsvc->empty())
        tsvc->process_expired();
}

inline void
uring_scheduler::process_completions()
{
    unsigned head;
    ::io_uring_cqe* cqe;
    unsigned consumed = 0;

    // Collect completed I/O ops locally; splice into completed_ops_
    // after the loop so do_one dispatches them one at a time.
    capy::work_queue local_ops;

    std::int64_t inflight_dec = 0;
    bool rearm_wakeup         = false;
    bool rearm_signal         = false;
    io_uring_for_each_cqe(&ring_, head, cqe)
    {
        void* ud = io_uring_cqe_get_data(cqe);
        if (ud == nullptr)
        {
            // Wakeup eventfd CQE: drain the eventfd byte. Not counted
            // by uring_inflight_; we never incremented for the
            // wakeup multishot SQE (its progress doesn't depend on
            // userspace getevents). During shutdown or on cancel, do
            // not re-arm.
            if (!shutting_down_ && cqe->res != -ECANCELED)
            {
                drain_wakeup_eventfd();
                // If multishot terminated (kernel dropped under memory
                // pressure or similar), defer re-arm until after
                // io_uring_cq_advance.
                if ((cqe->flags & IORING_CQE_F_MORE) == 0)
                    rearm_wakeup = true;
            }
        }
        else if (ud == &cancel_sentinel_)
        {
            // CQE for an ASYNC_CANCEL op — ignore; the actual op's
            // CQE arrives separately and is dispatched via cqe_func.
            // Cancels are one-shot, no F_MORE, decrement inflight.
            ++inflight_dec;
        }
        else if (ud == &signal_pipe_sentinel_)
        {
            // Signal self-pipe readiness. Defer multishot poll re-arm
            // until after io_uring_cq_advance if it terminated (F_MORE
            // cleared), then enqueue signal_drain_op_ to drain + deliver
            // in dispatch context. Not counted in uring_inflight_ (like
            // the wakeup eventfd poll): it stays armed for the ring's
            // lifetime. During shutdown or on cancel, do not re-arm or
            // enqueue drain work.
            if (!shutting_down_ && cqe->res != -ECANCELED)
            {
                if ((cqe->flags & IORING_CQE_F_MORE) == 0)
                    rearm_signal = true;
                bool expected = false;
                if (signal_drain_op_.queued_.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel,
                        std::memory_order_relaxed))
                {
                    // Balance the work_finished() do_one runs after dispatching.
                    work_started();
                    local_ops.push(&signal_drain_op_);
                }
            }
        }
        else
        {
            auto* iop = static_cast<uring_op*>(ud);
            // Nothing is left for a cancel to reach.
            if ((cqe->flags & IORING_CQE_F_MORE) == 0)
            {
                iop->sqe_set.store(false, std::memory_order_release);
                ++inflight_dec;
            }
            if (!iop->cqe_func)
            {
                iop->res = cqe->res;
                local_ops.push(iop);
            }
            else
            {
                (*iop->cqe_func)(iop, cqe->res, cqe->flags, local_ops);
            }
        }
        ++consumed;
    }
    if (inflight_dec)
        uring_inflight_.fetch_sub(inflight_dec, std::memory_order_acq_rel);

    if (consumed)
        io_uring_cq_advance(&ring_, consumed);

    if ((rearm_wakeup || wakeup_poll_lost_) && !shutting_down_)
        wakeup_poll_lost_ = !prep_multishot_poll(wakeup_eventfd_, nullptr);
    if ((rearm_signal || signal_poll_lost_) && !shutting_down_)
        signal_poll_lost_ =
            !prep_multishot_poll(signal_pipe_read_fd_, &signal_pipe_sentinel_);

    // On a runner thread, append to private_queue so CQE callbacks that
    // posted earlier in this loop stay ahead of local_ops in FIFO order
    // and dispatch_mutex_ is not taken under ring_mutex_.
    if (!local_ops.empty())
    {
        if (auto* f = uring_find_frame(this))
        {
            f->private_queue.splice(local_ops);
        }
        else
        {
            lock_type lock(dispatch_mutex_);
            completed_ops_.splice(local_ops);
            wake_one_locked();
        }
    }
}

inline void
uring_scheduler::submit_sqes_op::do_handler(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/) noexcept
{
    if (owner == nullptr)
        return; // shutdown drain — nothing to do; SQE storage is
                // kernel-mapped and discarded by io_uring_queue_exit.

    auto* self  = static_cast<submit_sqes_op*>(base);
    auto* sched = self->sched_;

    uring_scheduler::lock_type ring_lock(sched->ring_mutex_);
    sched->submit_op_posted_.store(false, std::memory_order_relaxed);
    ::io_uring_submit_and_get_events(&sched->ring_);
    if (!sched->waiting_cqe_)
        sched->process_completions();
}

inline void
uring_scheduler::submit_cancel_by_user_data(uring_op* target) noexcept
{
    {
        lock_type lock(ring_mutex_);
        cancel_op_locked(target);
    }
    // After queuing, so the woken leader's submit carries the cancel.
    interrupt_reactor();
}

inline bool
uring_scheduler::queue_cancel_locked(uring_op* target) noexcept
{
    io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe)
    {
        // A flush alone frees no space under SQPOLL until the kernel
        // thread consumes it.
        submit_issued();
        sqe = io_uring_get_sqe(&ring_);
    }
    if (!sqe)
        return false;

    prep_cancel_locked(sqe, target);
    return true;
}

inline void
uring_scheduler::prep_cancel_locked(
    io_uring_sqe* sqe, uring_op* target) noexcept
{
    io_uring_prep_cancel(sqe, target, 0);
    io_uring_sqe_set_data(sqe, &cancel_sentinel_);
    inflight_inc();
}

inline void
uring_scheduler::defer_cancel_locked(uring_op* op) noexcept
{
    deferred_cancels_.push_back(op);
    has_deferred_cancels_.store(true, std::memory_order_release);
}

inline void
uring_scheduler::cancel_op_locked(uring_op* op) noexcept
{
    if (!op->sqe_set.load(std::memory_order_acquire))
        return;
    if (queue_cancel_locked(op))
        return;
    defer_cancel_locked(op);
}

inline void
uring_scheduler::cancel_op_reaping_locked(uring_op* op) noexcept
{
    if (!op->sqe_set.load(std::memory_order_acquire))
        return;
    if (auto* sqe = io_uring_get_sqe(&ring_))
        prep_cancel_locked(sqe, op);
    else
        defer_cancel_locked(op);
}

inline void
uring_scheduler::cancel_ops(std::initializer_list<uring_op*> ops) noexcept
{
    cancel_ops([&]() noexcept {
        for (auto* op : ops)
            cancel_op_locked(op);
    });
}

template<class Cancel>
void
uring_scheduler::flush_after_cancel(int fd, Cancel&& cancel) noexcept
{
    // The flush can execute a queued write on `fd` inline; when the
    // fd is a pipe whose reader has already closed — service
    // shutdown closes impls one at a time, so teardown itself
    // creates that state — the kernel raises SIGPIPE.
    scoped_sigpipe_block no_sigpipe;

    interrupt_reactor();
    lock_type lock(ring_mutex_);
    cancel();
    if (submit_issued() < 0)
        neutralize_pending_locked(fd);
}

inline void
uring_op::on_cancel() noexcept
{
    // Paired with uring_link_sqe: with no SQE linked yet, the
    // initiator either sees the flag and completes without the kernel,
    // or links and queues the cancel itself.
    cancelled.store(true, std::memory_order_seq_cst);
    if (sched_ && sqe_set.load(std::memory_order_seq_cst))
        sched_->submit_cancel_by_user_data(this);
}

inline int
uring_scheduler::submit_retrying() noexcept
{
    int r;
    do
    {
        r = ::io_uring_submit(&ring_);
        if (r == -EBUSY)
            process_completions();
    }
    while (r == -EINTR || r == -EAGAIN || r == -EBUSY);
    return r;
}

inline int
uring_scheduler::submit_issued() noexcept
{
    bool const sqpoll = (ring_.flags & IORING_SETUP_SQPOLL) != 0;
    int r             = submit_retrying();
    // The kernel can take fewer entries than were flushed, and under
    // SQPOLL takes them later on its own thread.
    while (r >= 0 && ::io_uring_sq_ready(&ring_) > 0)
    {
        if (sqpoll)
            std::this_thread::yield();
        else if (r == 0)
            return -EBUSY;
        // Under SQPOLL this also wakes the kernel thread if it went idle.
        r = submit_retrying();
    }
    return r;
}

inline bool
uring_scheduler::queue_deferred_cancels() noexcept
{
    // A flush the kernel answers with EBUSY reaps completions, and a
    // handler there can defer another cancel; it lands in the member,
    // not in the batch being walked.
    std::vector<uring_op*> batch;
    batch.swap(deferred_cancels_);
    std::size_t kept = 0;
    for (auto* op : batch)
        if (!queue_cancel_locked(op))
            batch[kept++] = op;
    batch.resize(kept);
    batch.insert(
        batch.end(), deferred_cancels_.begin(), deferred_cancels_.end());
    deferred_cancels_.swap(batch);
    bool const empty = deferred_cancels_.empty();
    has_deferred_cancels_.store(!empty, std::memory_order_release);
    return empty;
}

inline ::io_uring_sqe*
uring_scheduler::acquire_sqe() noexcept
{
    if (has_deferred_cancels_.load(std::memory_order_relaxed) &&
        !queue_deferred_cancels())
        return nullptr;
    ::io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe)
    {
        // Under SQPOLL a submit only publishes the entries; slots free
        // as the kernel thread consumes them, so wait for that rather
        // than fail an ordinary op with EAGAIN.
        if (ring_.flags & IORING_SETUP_SQPOLL)
            submit_issued();
        else
            ::io_uring_submit(&ring_);
        sqe = ::io_uring_get_sqe(&ring_);
    }
    return sqe;
}

inline void
uring_scheduler::neutralize_pending_locked(int fd) noexcept
{
    // Without SQPOLL the kernel reads the SQ only inside
    // io_uring_enter, which runs under ring_mutex_, so everything from
    // its head on is still ours. The SQPOLL thread reads published
    // entries on its own; only the unpublished ones are safe to touch.
    auto& sq          = ring_.sq;
    bool const sqpoll = (ring_.flags & IORING_SETUP_SQPOLL) != 0;
    unsigned const from =
        sqpoll ? sq.sqe_head : __atomic_load_n(sq.khead, __ATOMIC_ACQUIRE);

    capy::work_queue local_ops;
    for (unsigned i = from; i != sq.sqe_tail; ++i)
    {
        auto* sqe = &sq.sqes[i & sq.ring_mask];
        // NOLINTNEXTLINE(performance-no-int-to-ptr) — user_data holds the address io_uring_sqe_set_data stored
        auto* ud = reinterpret_cast<void*>(sqe->user_data);
        if (sqe->fd != fd || ud == nullptr || ud == &cancel_sentinel_ ||
            ud == &signal_pipe_sentinel_)
            continue;
        auto* op = static_cast<uring_op*>(ud);
        ::io_uring_prep_nop(sqe);
        ::io_uring_sqe_set_data(sqe, &cancel_sentinel_);
        op->sqe_set.store(false, std::memory_order_release);
        if (!op->cqe_func)
        {
            op->res = -ECANCELED;
            local_ops.push(op);
        }
        else
        {
            (*op->cqe_func)(op, -ECANCELED, 0, local_ops);
        }
    }
    if (!local_ops.empty())
    {
        if (auto* f = uring_find_frame(this))
        {
            f->private_queue.splice(local_ops);
        }
        else
        {
            lock_type lock(dispatch_mutex_);
            completed_ops_.splice(local_ops);
            wake_one_locked();
        }
    }
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_SCHEDULER_HPP
