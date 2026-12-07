//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_SCHEDULER_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/capy/ex/work.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/detail/thread_local_ptr.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/reactor/reactor_defer_policy.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/conditionally_enabled_event.hpp>

namespace boost::corosio::detail {

// Forward declarations
class reactor_scheduler;

/** A deregistered descriptor whose owner must outlive the reactor pass
    that may still hold it.

    An event the reactor has already read from the kernel can name a
    descriptor that another thread closes before the reactor queues it.
    The closing thread hands over a reference instead of dropping it, so
    the owner is neither freed nor recycled until that pass ends.
*/
struct reactor_retirable
{
    // All four fields are guarded by the scheduler's mutex.

    /// Next in the scheduler's retired list.
    reactor_retirable* retired_next_ = nullptr;

    /// Owner reference held until the pass ends.
    object_ref retired_ref_;

    /// Next in a settling thread's list of references to drop.
    reactor_retirable* dropped_next_ = nullptr;

    /// Owner reference waiting to be dropped outside the mutex.
    object_ref dropped_ref_;

    /// Move @p keep into a queued completion, if one is pending.
    virtual void hand_off(object_ref& keep) noexcept = 0;

protected:
    ~reactor_retirable() = default;
};

/** Per-thread state for a reactor scheduler.

    Each thread running a scheduler's event loop has one of these
    on a thread-local stack. It holds a private work queue and
    inline completion budget for speculative I/O fast paths.
*/
struct BOOST_COROSIO_SYMBOL_VISIBLE reactor_scheduler_context
{
    /// Scheduler this context belongs to.
    reactor_scheduler const* key;

    /// Next context frame on this thread's stack.
    reactor_scheduler_context* next;

    /// Private work queue for reduced contention.
    capy::work_queue private_queue;

    /// Unflushed work count for the private queue.
    std::int64_t private_outstanding_work;

    /// Remaining inline completions allowed this cycle.
    int inline_budget;

    /// Maximum inline budget (adaptive, 2-16).
    int inline_budget_max;

    /// True if no other thread absorbed queued work last cycle.
    bool unassisted;

    /// True if the current work item ran no user handler.
    bool compensating_work;

    /// Construct a context frame linked to @a n.
    reactor_scheduler_context(
        reactor_scheduler const* k, reactor_scheduler_context* n);
};

/// Thread-local context stack for reactor schedulers.
inline thread_local_ptr<reactor_scheduler_context> reactor_context_stack;

/// Find the context frame for a scheduler on this thread.
inline reactor_scheduler_context*
reactor_find_context(reactor_scheduler const* self) noexcept
{
    for (auto* c = reactor_context_stack.get(); c != nullptr; c = c->next)
    {
        if (c->key == self)
            return c;
    }
    return nullptr;
}

/** Non-template base for reactor-backed scheduler implementations.

    Provides the complete threading model shared by epoll, kqueue,
    and select schedulers: signal state machine, inline completion
    budget, work counting, run/poll methods, and the do_one event
    loop.

    Derived classes provide platform-specific hooks by overriding:
    - `run_task(lock, ctx)` to run the reactor poll
    - `interrupt_reactor()` to wake a blocked reactor

    De-templated from the original CRTP design to eliminate
    duplicate instantiations when multiple backends are compiled
    into the same binary. Virtual dispatch for run_task (called
    once per reactor cycle, before a blocking syscall) has
    negligible overhead.

    @par Thread Safety
    All public member functions are thread-safe.
*/
class reactor_scheduler : public scheduler
{
public:
    using context_type = reactor_scheduler_context;
    using mutex_type   = conditionally_enabled_mutex;
    using lock_type    = mutex_type::scoped_lock;
    using event_type   = conditionally_enabled_event;

    /// Post a coroutine for deferred execution.
    void post(std::coroutine_handle<> h) const override;

    /// Post a scheduler operation for deferred execution.
    void post(scheduler_op* h) const override;

    /** Release an owner reference once no reactor pass can hold `d`.

        Called after a descriptor is deregistered. If a reactor pass is
        running, `keep` is parked on `d` until that pass ends. Then, or
        at once if no pass is running, it moves to `d`'s queued
        invocation if `d` is queued, and is dropped otherwise.

        @param d The deregistered descriptor.
        @param keep A reference to the descriptor's owner.
    */
    void retire_descriptor(reactor_retirable& d, object_ref keep) const;

    /// Post a work item for deferred execution.
    void post(capy::work_item&&) const override;

    /// Return true if called from a thread running this scheduler.
    bool running_in_this_thread() const noexcept override;

    /// Request the scheduler to stop dispatching handlers.
    void stop() override;

    /// Return true if the scheduler has been stopped.
    bool stopped() const noexcept override;

    /// Reset the stopped state so `run()` can resume.
    void restart() override;

    /// Run the event loop until no work remains.
    std::size_t run() override;

    /// Run until one handler completes or no work remains.
    std::size_t run_one() override;

    /// Run until one handler completes or @a usec elapses.
    std::size_t wait_one(long usec) override;

    /// Run ready handlers without blocking.
    std::size_t poll() override;

    /// Run at most one ready handler without blocking.
    std::size_t poll_one() override;

    /// Increment the outstanding work count.
    void work_started() noexcept override;

    /// Decrement the outstanding work count, stopping on zero.
    void work_finished() noexcept override;

    /** Increment outstanding work for a newly parked I/O operation.

        In single-threaded mode on the scheduler thread, batches the
        increment into `private_outstanding_work` so `work_cleanup`
        cancels it against the running handler's own work unit without
        atomic operations.
    */
    void work_started_for_io() noexcept;

    /** Reset the thread's inline completion budget.

        Called at the start of each posted completion handler to
        grant a fresh budget for speculative inline completions.
    */
    void reset_inline_budget() const noexcept;

    /// Reset the inline completion budget on an already-known context frame.
    void reset_inline_budget(context_type& ctx) const noexcept;

    /** Consume one unit of inline budget if available.

        @return True if budget was available and consumed.
    */
    bool try_consume_inline_budget() const noexcept;

    /** Offset a forthcoming work_finished from work_cleanup.

        Called by descriptor_state when all I/O returned EAGAIN and
        no handler will be executed. Must be called from a scheduler
        thread.
    */
    /** Note that an op was parked outside the usual registration path.

        A reactor that builds its poll set from parked ops must rebuild
        it; one the kernel tracks needs nothing.
    */
    virtual void notify_reparked() const {}

    void compensating_work_started() const noexcept;

    /** Post an operation whose work is already counted.

        The posting thread touches nothing of the scheduler after this
        returns, unlike a @ref post followed by @ref work_finished: once
        posted, the operation can complete and let its context be
        destroyed.

        @pre work_started() was called for @p op.

        @param op The operation to post.
    */
    void post_counted(scheduler_op* op) const;

    /** Post completed operations for deferred invocation.

        If called from a thread running this scheduler, operations
        go to the thread's private queue (fast path). Otherwise,
        operations are added to the global queue under mutex and a
        waiter is signaled.

        @pre work_started() must have been called for each operation.

        @param ops Queue of operations to post.
    */
    void post_deferred_completions(capy::work_queue& ops) const;

    /** Apply runtime configuration to the scheduler.

        Called by `io_context` after construction. Values that do
        not apply to this backend are silently ignored.

        @pre `max_events` is in [ 1, `INT_MAX` ] and `budget_max` is at
            most `INT_MAX`; `io_context` validates both.

        @param max_events  Event buffer size for epoll/kqueue.
        @param budget_init Starting inline completion budget.
        @param budget_max  Hard ceiling on adaptive budget ramp-up.
        @param unassisted  Budget when single-threaded.
    */
    virtual void configure_reactor(
        unsigned max_events,
        unsigned budget_init,
        unsigned budget_max,
        unsigned unassisted);

    /// Return the configured initial inline budget.
    unsigned inline_budget_initial() const noexcept
    {
        return inline_budget_initial_;
    }

    /// Return true when scheduler locking is disabled (fully-lockless tier).
    bool scheduler_locking_disabled() const noexcept override
    {
        return scheduler_locking_disabled_;
    }

    void configure_threading(threading_config cfg) noexcept override
    {
        scheduler_locking_disabled_ = !cfg.scheduler_locking;
        // reactor_io_locking takes effect at descriptor registration (see the
        // register_descriptor overrides), not here.
        reactor_io_locking_ = cfg.reactor_io_locking;
        one_thread_         = cfg.one_thread;
        mutex_.set_enabled(cfg.scheduler_locking);
        cond_.set_enabled(cfg.scheduler_locking);
    }

protected:
    bool scheduler_locking_disabled_ = false;
    bool reactor_io_locking_         = true;
    bool one_thread_                 = false;

    reactor_scheduler() = default;

    /// Destroy, destroying whatever was posted after the drain.
    ~reactor_scheduler() override;

    /** Drain completed_ops during shutdown.

        Pops all operations from the global queue and destroys them,
        skipping the task sentinel. Signals all waiting threads.
        Derived classes call this from their shutdown() override
        before performing platform-specific cleanup.
    */
    void shutdown_drain();

    /// Destroy every queued operation without running it.
    void destroy_queued(lock_type& lock) noexcept;

    /// RAII guard that re-inserts the task sentinel after `run_task`.
    struct task_cleanup
    {
        reactor_scheduler const* sched;
        lock_type* lock;
        context_type& ctx;
        ~task_cleanup();
    };

    // Runtime-configurable reactor tuning parameters.
    // Defaults match the library's built-in values.
    unsigned max_events_per_poll_   = 128;
    unsigned inline_budget_initial_ = 2;
    unsigned inline_budget_max_     = 16;
    unsigned unassisted_budget_     = 4;

    std::atomic<bool> stopped_{false};

    /// Sentinel op that triggers a reactor poll when dequeued.
    struct task_op final : scheduler_op
    {
        // LCOV_EXCL_START: the sentinel is intercepted by pointer
        // identity; its virtuals exist for vtable completeness.
        void operator()() override {}
        void destroy() override {}
        // LCOV_EXCL_STOP
    };
    task_op task_op_;

    alignas(64) mutable std::atomic<std::int64_t> outstanding_work_{0};

    /// Bit 0 of `state_`: set when the condvar should be signaled.
    static constexpr std::size_t signaled_bit = 1;

    /// Increment per waiting thread in `state_`.
    static constexpr std::size_t waiter_increment = 2;

    alignas(64) mutable mutex_type mutex_{true};
    mutable event_type cond_{true};
    mutable capy::work_queue completed_ops_;
    mutable std::size_t state_ = 0;
    mutable std::atomic<bool> task_running_{false};
    mutable bool task_interrupted_ = false;
    // Set while the sentinel waits behind queued handlers (guarded by
    // mutex_).
    bool task_deferred_ = false;
    // Whether waiting is paying off (guarded by mutex_).
    reactor_defer_policy defer_policy_;

    // Descriptors retired during the running reactor pass (guarded by
    // mutex_).
    mutable reactor_retirable* retired_ = nullptr;

    /// Settle every descriptor retired before the current pass ended.
    /// @pre `lock` holds `mutex_`; it is held again on return.
    void settle_retired(lock_type& lock) const;

    /// Move what an enclosing handler on this thread queued privately
    /// to the shared queue. @pre `mutex_` is held.
    void adopt_enclosing_work(context_type const& ctx);

    /** Run the platform-specific reactor poll.

        @par Postconditions
        `lock` is owned on return, however the poll ended. An
        implementation that unlocks around the blocking call owes the
        caller a matching re-acquire on every path out, including the
        errors it retries rather than reports.
    */
    virtual void
    run_task(lock_type& lock, context_type& ctx, long timeout_us) = 0;

    /// Wake a blocked reactor (e.g. write to eventfd or pipe).
    virtual void interrupt_reactor() const = 0;

    /// Wake the reactor whenever the earliest timer changes.
    void on_timer_service_attached(timer_service& svc) override;

private:
    struct work_cleanup
    {
        reactor_scheduler* sched;
        lock_type* lock;
        context_type& ctx;
        ~work_cleanup();
    };

    std::size_t do_one(lock_type& lock, long timeout_us, context_type& ctx);

    void signal_all(lock_type& lock) const;
    bool maybe_unlock_and_signal_one(lock_type& lock) const;
    bool unlock_and_signal_one(lock_type& lock) const;
    void clear_signal() const;
    void wait_for_signal(lock_type& lock) const;
    void wait_for_signal_for(lock_type& lock, long timeout_us) const;
    void wake_one_thread_and_unlock(lock_type& lock) const;
};

/** RAII guard that pushes/pops a scheduler context frame.

    On construction, pushes a new context frame onto the
    thread-local stack. On destruction, drains any remaining
    private queue items to the global queue and pops the frame.
*/
struct reactor_thread_context_guard
{
    /// The context frame managed by this guard.
    reactor_scheduler_context frame_;

    /// Marks the scheduler innermost for the executor's fast check.
    running_scheduler_guard running_;

    /// Construct the guard, pushing a frame for @a sched.
    explicit reactor_thread_context_guard(
        reactor_scheduler const* sched) noexcept
        : frame_(sched, reactor_context_stack.get())
        , running_(sched)
    {
        reactor_context_stack.set(&frame_);
    }

    /** Destroy the guard, popping the frame.

        The private queue is empty here by invariant: work_cleanup and
        task_cleanup splice it to the global queue after every handler
        and every reactor pass.
    */
    ~reactor_thread_context_guard() noexcept
    {
        reactor_context_stack.set(frame_.next);
    }
};

// ---- Inline implementations ------------------------------------------------

inline reactor_scheduler_context::reactor_scheduler_context(
    reactor_scheduler const* k, reactor_scheduler_context* n)
    : key(k)
    , next(n)
    , private_outstanding_work(0)
    , inline_budget(0)
    , inline_budget_max(static_cast<int>(k->inline_budget_initial()))
    , unassisted(false)
    , compensating_work(false)
{
}

inline void
reactor_scheduler::configure_reactor(
    unsigned max_events,
    unsigned budget_init,
    unsigned budget_max,
    unsigned unassisted)
{
    BOOST_COROSIO_ASSERT(
        max_events >= 1 &&
        max_events <= static_cast<unsigned>((std::numeric_limits<int>::max)()));
    BOOST_COROSIO_ASSERT(
        budget_max <= static_cast<unsigned>((std::numeric_limits<int>::max)()));

    // Clamp initial and unassisted to budget_max.
    if (budget_init > budget_max)
        budget_init = budget_max;
    if (unassisted > budget_max)
        unassisted = budget_max;

    max_events_per_poll_   = max_events;
    inline_budget_initial_ = budget_init;
    inline_budget_max_     = budget_max;
    unassisted_budget_     = unassisted;
}

inline void
reactor_scheduler::reset_inline_budget(context_type& ctx) const noexcept
{
    if (inline_budget_max_ == 0)
        return;

    // Cap when no other thread absorbed queued work
    if (ctx.unassisted)
    {
        ctx.inline_budget_max = static_cast<int>(unassisted_budget_);
        ctx.inline_budget     = static_cast<int>(unassisted_budget_);
        return;
    }
    // Ramp up when previous cycle fully consumed budget.
    // max(1, ...) ensures the doubling escapes zero.
    // Doubled in a wider type: the cap may be as large as INT_MAX.
    if (ctx.inline_budget == 0)
    {
        long long const doubled = 2LL * (std::max)(1, ctx.inline_budget_max);
        long long const cap     = inline_budget_max_;
        ctx.inline_budget_max   = static_cast<int>((std::min)(doubled, cap));
    }
    else if (ctx.inline_budget < ctx.inline_budget_max)
    {
        ctx.inline_budget_max = static_cast<int>(inline_budget_initial_);
    }
    ctx.inline_budget = ctx.inline_budget_max;
}

inline void
reactor_scheduler::reset_inline_budget() const noexcept
{
    if (inline_budget_max_ == 0)
        return;
    if (auto* ctx = reactor_find_context(this))
        reset_inline_budget(*ctx);
}

inline bool
reactor_scheduler::try_consume_inline_budget() const noexcept
{
    if (inline_budget_max_ == 0)
        return false;
    if (auto* ctx = reactor_find_context(this))
    {
        if (ctx->inline_budget > 0)
        {
            --ctx->inline_budget;
            return true;
        }
    }
    return false;
}

inline void
reactor_scheduler::post(std::coroutine_handle<> h) const
{
    struct post_handler final : scheduler_op
    {
        std::coroutine_handle<> h_;

        explicit post_handler(std::coroutine_handle<> h) : h_(h) {}
        ~post_handler() override = default;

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
            saved.destroy();
        }
    };

    auto ph = std::make_unique<post_handler>(h);

    if (auto* ctx = reactor_find_context(this))
    {
        ++ctx->private_outstanding_work;
        ctx->private_queue.push(ph.release());
        return;
    }

    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    lock_type lock(mutex_);
    completed_ops_.push(ph.release());
    wake_one_thread_and_unlock(lock);
}

inline void
reactor_scheduler::post(scheduler_op* h) const
{
    if (auto* ctx = reactor_find_context(this))
    {
        ++ctx->private_outstanding_work;
        ctx->private_queue.push(h);
        return;
    }

    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    lock_type lock(mutex_);
    completed_ops_.push(h);
    wake_one_thread_and_unlock(lock);
}

inline void
reactor_scheduler::post(capy::work_item&& w) const
{
    if (auto* ctx = reactor_find_context(this))
    {
        ++ctx->private_outstanding_work;
        ctx->private_queue.push(std::move(w));
        return;
    }

    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    lock_type lock(mutex_);
    completed_ops_.push(std::move(w));
    wake_one_thread_and_unlock(lock);
}

inline bool
reactor_scheduler::running_in_this_thread() const noexcept
{
    return reactor_find_context(this) != nullptr;
}

inline void
reactor_scheduler::stop()
{
    lock_type lock(mutex_);
    if (!stopped_.load(std::memory_order_acquire))
    {
        stopped_.store(true, std::memory_order_release);
        signal_all(lock);
        interrupt_reactor();
    }
}

inline bool
reactor_scheduler::stopped() const noexcept
{
    return stopped_.load(std::memory_order_acquire);
}

inline void
reactor_scheduler::restart()
{
    stopped_.store(false, std::memory_order_release);
}

inline std::size_t
reactor_scheduler::run()
{
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    reactor_thread_context_guard ctx(this);
    lock_type lock(mutex_);
    adopt_enclosing_work(ctx.frame_);

    std::size_t n = 0;
    for (;;)
    {
        if (!do_one(lock, -1, ctx.frame_))
            break;
        if (n != (std::numeric_limits<std::size_t>::max)())
            ++n;
        if (!lock.owns_lock())
            lock.lock();
    }
    return n;
}

inline std::size_t
reactor_scheduler::run_one()
{
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    reactor_thread_context_guard ctx(this);
    lock_type lock(mutex_);
    adopt_enclosing_work(ctx.frame_);
    return do_one(lock, -1, ctx.frame_);
}

inline std::size_t
reactor_scheduler::wait_one(long usec)
{
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    reactor_thread_context_guard ctx(this);
    lock_type lock(mutex_);
    adopt_enclosing_work(ctx.frame_);
    return do_one(lock, usec, ctx.frame_);
}

inline std::size_t
reactor_scheduler::poll()
{
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    reactor_thread_context_guard ctx(this);
    lock_type lock(mutex_);
    adopt_enclosing_work(ctx.frame_);

    std::size_t n = 0;
    for (;;)
    {
        if (!do_one(lock, 0, ctx.frame_))
            break;
        if (n != (std::numeric_limits<std::size_t>::max)())
            ++n;
        if (!lock.owns_lock())
            lock.lock();
    }
    return n;
}

inline std::size_t
reactor_scheduler::poll_one()
{
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    reactor_thread_context_guard ctx(this);
    lock_type lock(mutex_);
    adopt_enclosing_work(ctx.frame_);
    return do_one(lock, 0, ctx.frame_);
}

inline void
reactor_scheduler::work_started() noexcept
{
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
}

inline void
reactor_scheduler::work_started_for_io() noexcept
{
    if (one_thread_)
    {
        if (auto* ctx = reactor_find_context(this))
        {
            ++ctx->private_outstanding_work;
            return;
        }
    }
    work_started();
}

inline void
reactor_scheduler::work_finished() noexcept
{
    if (outstanding_work_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        stop();
}

inline void
reactor_scheduler::compensating_work_started() const noexcept
{
    auto* ctx = reactor_find_context(this);
    if (ctx)
    {
        ++ctx->private_outstanding_work;
        ctx->compensating_work = true;
    }
}

inline void
reactor_scheduler::post_counted(scheduler_op* op) const
{
    if (auto* ctx = reactor_find_context(this))
    {
        ctx->private_queue.push(op);
        return;
    }

    lock_type lock(mutex_);
    completed_ops_.push(op);
    wake_one_thread_and_unlock(lock);
}

inline void
reactor_scheduler::post_deferred_completions(capy::work_queue& ops) const
{
    if (ops.empty())
        return;

    if (auto* ctx = reactor_find_context(this))
    {
        ctx->private_queue.splice(ops);
        return;
    }

    lock_type lock(mutex_);
    completed_ops_.splice(ops);
    wake_one_thread_and_unlock(lock);
}

inline void
reactor_scheduler::retire_descriptor(
    reactor_retirable& d, object_ref keep) const
{
    lock_type lock(mutex_);
    if (!task_running_.load(std::memory_order_relaxed))
    {
        // No pass can hold an event, but an earlier one may have
        // queued d.
        d.hand_off(keep);
        return;
    }
    // Already parked for this pass: the held reference suffices.
    if (d.retired_ref_)
        return;
    d.retired_ref_  = std::move(keep);
    d.retired_next_ = retired_;
    retired_        = &d;
}

inline void
reactor_scheduler::adopt_enclosing_work(context_type const& ctx)
{
    // A run nested in a handler would otherwise never see what that
    // handler posted: it stays in the handler's frame until it returns.
    for (auto* c = ctx.next; c != nullptr; c = c->next)
    {
        if (c->key != this)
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
reactor_scheduler::settle_retired(lock_type& lock) const
{
    // Handed off under the lock, since a later pass may retire the same
    // descriptor again as soon as it is released. A reference that is
    // not handed off may be the owner's last, and its release recycles
    // through the pool mutex, so it is dropped with the lock released.
    reactor_retirable* dropped = nullptr;
    while (auto* d = retired_)
    {
        retired_         = d->retired_next_;
        d->retired_next_ = nullptr;
        auto keep        = std::move(d->retired_ref_);
        d->hand_off(keep);
        // A drop already pending keeps the owner alive, so this one
        // cannot be the last and is released here.
        if (!keep || d->dropped_ref_)
            continue;
        d->dropped_ref_  = std::move(keep);
        d->dropped_next_ = dropped;
        dropped          = d;
    }
    while (auto* d = dropped)
    {
        dropped          = d->dropped_next_;
        d->dropped_next_ = nullptr;
        auto keep        = std::move(d->dropped_ref_);
        lock.unlock();
        keep.reset();
        lock.lock();
    }
}

inline void
reactor_scheduler::on_timer_service_attached(timer_service& svc)
{
    svc.set_on_earliest_changed(timer_service::callback(this, [](void* p) {
        static_cast<reactor_scheduler*>(p)->interrupt_reactor();
    }));
}

inline void
reactor_scheduler::shutdown_drain()
{
    wait_cancels_posting();

    lock_type lock(mutex_);
    settle_retired(lock);
    destroy_queued(lock);
    signal_all(lock);
}

inline reactor_scheduler::~reactor_scheduler()
{
    // Services give up their work in shutdown(), but anything posted
    // after the drain, such as from a destructor, is still destroyed.
    lock_type lock(mutex_);
    destroy_queued(lock);
}

inline void
reactor_scheduler::destroy_queued(lock_type& lock) noexcept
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
reactor_scheduler::signal_all(lock_type&) const
{
    state_ |= signaled_bit;
    cond_.notify_all();
}

inline bool
reactor_scheduler::maybe_unlock_and_signal_one(lock_type& lock) const
{
    state_ |= signaled_bit;
    if (state_ > signaled_bit)
    {
        // Signalled before unlocking: a post from another context's
        // thread may be the last touch of this scheduler before the
        // posted work runs, finishes and lets it be destroyed.
        cond_.notify_one();
        lock.unlock();
        return true;
    }
    return false;
}

inline bool
reactor_scheduler::unlock_and_signal_one(lock_type& lock) const
{
    state_ |= signaled_bit;
    bool have_waiters = state_ > signaled_bit;
    lock.unlock();
    if (have_waiters)
        cond_.notify_one();
    return have_waiters;
}

inline void
reactor_scheduler::clear_signal() const
{
    state_ &= ~signaled_bit;
}

inline void
reactor_scheduler::wait_for_signal(lock_type& lock) const
{
    while ((state_ & signaled_bit) == 0)
    {
        state_ += waiter_increment;
        cond_.wait(lock);
        state_ -= waiter_increment;
    }
}

inline void
reactor_scheduler::wait_for_signal_for(lock_type& lock, long timeout_us) const
{
    if ((state_ & signaled_bit) == 0)
    {
        state_ += waiter_increment;
        cond_.wait_for(lock, std::chrono::microseconds(timeout_us));
        state_ -= waiter_increment;
    }
}

inline void
reactor_scheduler::wake_one_thread_and_unlock(lock_type& lock) const
{
    if (maybe_unlock_and_signal_one(lock))
        return;

    if (task_running_.load(std::memory_order_relaxed) && !task_interrupted_)
    {
        task_interrupted_ = true;
        // Under the lock, for the same reason as the signal above.
        interrupt_reactor();
        lock.unlock();
    }
    else
    {
        lock.unlock();
    }
}

inline reactor_scheduler::work_cleanup::~work_cleanup()
{
    std::int64_t produced = ctx.private_outstanding_work;
    if (produced > 1)
        sched->outstanding_work_.fetch_add(
            produced - 1, std::memory_order_relaxed);
    else if (produced < 1)
        sched->work_finished();
    ctx.private_outstanding_work = 0;

    if (!ctx.private_queue.empty())
    {
        lock->lock();
        sched->completed_ops_.splice(ctx.private_queue);
        if (!sched->one_thread_)
            sched->wake_one_thread_and_unlock(*lock);
    }
}

inline reactor_scheduler::task_cleanup::~task_cleanup()
{
    if (ctx.private_outstanding_work > 0)
    {
        sched->outstanding_work_.fetch_add(
            ctx.private_outstanding_work, std::memory_order_relaxed);
        ctx.private_outstanding_work = 0;
    }

    if (!ctx.private_queue.empty())
    {
        if (!lock->owns_lock())
            lock->lock();
        sched->completed_ops_.splice(ctx.private_queue);
    }
}

inline std::size_t
reactor_scheduler::do_one(lock_type& lock, long timeout_us, context_type& ctx)
{
    for (;;)
    {
        if (stopped_.load(std::memory_order_acquire))
        {
            // The next run is scored afresh, but a deferral left pending
            // stays marked: clearing the mark would let a loop of short
            // runs defer the sentinel forever.
            defer_policy_.reset();
            return 0;
        }

        auto item = completed_ops_.pop();

        // Handle reactor sentinel — time to poll for I/O
        if (item.target() == &task_op_)
        {
            std::ignore        = item.release();
            bool more_handlers = !completed_ops_.empty();

            // Handlers queued here usually start the next I/O
            // themselves, so running them first can save a reactor pass.
            // Defer at most once in a row so reposting work cannot
            // starve I/O. poll() and poll_one() don't defer: the reactor
            // turn they would skip may be their last before returning.
            if (task_deferred_)
            {
                task_deferred_ = false;
                defer_policy_.on_deferred_turn(more_handlers);
            }
            else if (more_handlers && timeout_us != 0)
            {
                if (defer_policy_.may_defer())
                {
                    task_deferred_ = true;
                    completed_ops_.push(&task_op_);
                    continue;
                }
                defer_policy_.on_polled_instead();
            }

            if (!more_handlers &&
                outstanding_work_.load(std::memory_order_acquire) == 0)
            {
                completed_ops_.push(&task_op_);
                return 0;
            }

            long task_timeout_us = more_handlers ? 0 : timeout_us;
            task_interrupted_    = task_timeout_us == 0;
            task_running_.store(true, std::memory_order_seq_cst);

            // Wake a peer to take the pending handlers while this thread
            // polls the reactor; skipped when one_thread_ (no peer exists).
            if (more_handlers && !one_thread_)
                unlock_and_signal_one(lock);

            try
            {
                run_task(lock, ctx, task_timeout_us);
            }
            catch (...)
            {
                // Without the sentinel no later run could poll, and a peer
                // parked behind this pass would wait for it forever.
                if (!lock.owns_lock())
                    lock.lock();
                task_running_.store(false, std::memory_order_relaxed);
                completed_ops_.push(&task_op_);
                signal_all(lock);
                throw;
            }

            task_running_.store(false, std::memory_order_relaxed);
            bool const idle = completed_ops_.empty();
            completed_ops_.push(&task_op_);
            settle_retired(lock);
            // A bounded call blocks at most once, then finishes as a poll
            // does, running what its pass queued.
            if (!more_handlers && timeout_us > 0)
                timeout_us = 0;
            // A poll ends once a pass leaves nothing queued; going round
            // again would only repeat the pass. A peer that found the
            // queue empty during the pass may be asleep, so it is woken
            // to take the sentinel.
            if (timeout_us == 0 && idle)
            {
                maybe_unlock_and_signal_one(lock);
                return 0;
            }
            continue;
        }

        // Handle ready entry (op or continuation)
        if (item)
        {
            bool more = !completed_ops_.empty();

            if (more && !one_thread_)
            {
                // Wake a peer for the remaining work; unassisted if none
                // was parked to take it.
                ctx.unassisted = !unlock_and_signal_one(lock);
            }
            else
            {
                // No peer to wake (one_thread_, or nothing more queued).
                ctx.unassisted = more;
                lock.unlock();
            }

            ctx.compensating_work = false;
            {
                [[maybe_unused]] work_cleanup on_exit{this, &lock, ctx};
                item.resume();
            }
            if (ctx.compensating_work)
            {
                if (!lock.owns_lock())
                    lock.lock();
                continue;
            }
            return 1;
        }

        if (outstanding_work_.load(std::memory_order_acquire) == 0 ||
            timeout_us == 0)
            return 0;

        clear_signal();
        if (timeout_us < 0)
        {
            wait_for_signal(lock);
        }
        else
        {
            wait_for_signal_for(lock, timeout_us);
            // A bounded call blocks once, so its caller can check its
            // deadline; another thread may hold the reactor for good.
            timeout_us = 0;
        }
    }
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_REACTOR_REACTOR_SCHEDULER_HPP
