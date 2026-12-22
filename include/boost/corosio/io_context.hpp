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

#ifndef BOOST_COROSIO_IO_CONTEXT_HPP
#define BOOST_COROSIO_IO_CONTEXT_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/detail/scheduler.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/frame_allocator.hpp>

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <limits>
#include <thread>

namespace boost::corosio {

/** Selects which internal locks the scheduler and reactor elide,
    trading thread-safety guarantees for reduced synchronization
    overhead.

    This is the analog of Boost.Asio's `SAFE` / `UNSAFE_IO` / `UNSAFE`
    concurrency hint constants. The tier is chosen explicitly, not derived
    from the `concurrency_hint`. (The reverse does apply: a lockless tier
    reduces the effective hint used for performance tuning to 1.)

    @see @ref io_context_options::locking
*/
enum class locking_mode
{
    /** Full thread safety (default). All locks enabled; equivalent to
        Boost.Asio's `SAFE`/`DEFAULT`. Any thread may use the context. */
    safe,

    /** Disable only the per-descriptor I/O locks; keep scheduler locking.
        Equivalent to Boost.Asio's `UNSAFE_IO`. A single thread must run
        and drive the context. That thread must also issue every stop
        request that reaches an I/O operation, since a stop callback
        cancels the operation under the elided lock. Resolver and POSIX
        file services remain available, because they rely on scheduler
        locking, which stays on. */
    unsafe_io,

    /** Disable all locking (fully lockless). Equivalent to Boost.Asio's
        `UNSAFE`.

        @par Restrictions
        - Only one thread may call `run()` (or any run variant).
        - Posting work from another thread is undefined behavior.
        - DNS resolution returns `operation_not_supported`, except on
          IOCP, whose resolver does not use the thread pool.
        - POSIX file I/O returns `operation_not_supported`.
        - `win_object_handle::assign()` returns `operation_not_supported`.
        - Signal sets should not be shared across contexts. At most one
          context in the process may hold signal sets, since delivery to
          the others would be posted from a foreign thread. */
    unsafe
};

/** Selects whether the IOCP backend puts the sockets and files it
    opens in `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode.

    In the mode, an operation that succeeds as soon as it is issued
    queues no completion packet. Its result reaches the caller without
    a trip through the completion port. Within the inline
    completion budget, a transfer of at most 16 KiB resumes the
    awaiting coroutine at once; a larger one, or one past the budget,
    is queued to the context instead.

    The mode belongs to the socket or file, so a duplicate of the
    handle shares it while the context holds the original. Code that
    uses such a handle must not wait for a packet after an operation
    that succeeds at once, or it waits forever. `release()` takes the
    handle out of the mode as it detaches it from the completion port.
    Before Windows 8.1 a socket cannot be detached and keeps the mode.
    Choose `disabled` for a context whose handles reach code that does
    not expect the mode.

    The mode is set only where Windows supports it: never on a socket
    whose provider does not return IFS handles. Handles adopted through
    `assign()` are never put in the mode, but one that already has it
    is accepted. Ignored on other backends.

    @see @ref io_context_options::skip_on_success
*/
enum class skip_on_success_mode
{
    /** Set the mode where it saves work (default): when the context's
        inline completion budget is above zero. With no budget, a
        result that skipped the port would have to be queued to it
        anyway, at the cost of an extra system call. A context built
        with options left at their defaults and `concurrency_hint > 1`
        has no budget, so the mode stays off. */
    automatic,

    /** Set the mode on every socket, accepted connection and file the
        context opens. Listeners complete no transfers and never get it. */
    enabled,

    /// Never set the mode; every completion goes through the port.
    disabled
};

/** Configures scheduler and reactor tuning for an @ref io_context.

    All fields have defaults that match the library's built-in
    values, so constructing a default `io_context_options` produces
    identical behavior to an unconfigured context.

    Options that apply only to a specific backend family are ignored
    when the active backend does not use them. The exceptions are
    `max_events_per_poll`, range-checked on every platform with a
    reactor backend, and `inline_budget_max`, range-checked on every
    platform.

    @par Example
    @par !example configure

    @see @ref io_context, @ref native_io_context
*/
struct io_context_options
{
    /** Maximum events fetched per reactor poll call.

        Controls the buffer size passed to `epoll_wait()` or
        `kevent()`. Larger values reduce syscall frequency under
        high load. Smaller values improve fairness between
        connections. Must be in [ 1, `INT_MAX` ]. Where epoll is
        available, it must also not exceed
        `INT_MAX / sizeof(epoll_event)`, the most events one epoll wait
        accepts. Validated on platforms with a reactor backend,
        whichever backend is active, but only the epoll and kqueue
        backends use it.
    */
    unsigned max_events_per_poll = 128;

    /** Starting inline completion budget per handler chain.

        After a posted handler executes, the reactor grants this
        many speculative inline completions before forcing a
        re-queue. Applies to reactor backends only.

        @note Constructing an `io_context` from options with
        `concurrency_hint > 1` and all three budget fields at their
        defaults overrides them to disable inline completion, giving
        post-everything mode.
        Multi-thread workloads benefit from cross-thread work-stealing.
        Setting any budget field to a non-default
            value disables the override.
    */
    unsigned inline_budget_initial = 2;

    /** Maximum inline completion budget per handler chain.

        On reactor backends, the budget doubles each cycle it is fully
        consumed, up to this ceiling. When work is queued with no
        assisting thread, it resets to `unassisted_budget` instead.
        On `io_uring` and IOCP, this value sets the fixed per-handler
        inline budget directly. Adaptive ramp-up, `inline_budget_initial`
        and `unassisted_budget` are reactor-only; the
        `concurrency_hint > 1` override also applies to IOCP. Setting
        `0` disables inline completions on every backend. Must be in
        [ 0, `INT_MAX` ]; validated on every platform.
    */
    unsigned inline_budget_max = 16;

    /** Inline budget when no other thread assists the reactor.

        When only one thread is running the event loop, this
        value caps the inline budget to preserve fairness.
        Applies to reactor backends only.
    */
    unsigned unassisted_budget = 4;

    /** Thread pool size for blocking I/O (file I/O, DNS resolution).

        Sets the number of worker threads in the shared thread pool
        used by POSIX file services and DNS resolution. Must be at
        least 1. Applies to POSIX backends only; ignored on IOCP
        where file I/O uses native overlapped I/O.
    */
    unsigned thread_pool_size = 1;

    /** Thread-safety tier. See @ref locking_mode for the tiers and their
        restrictions.
    */
    locking_mode locking = locking_mode::safe;

    /** Whether IOCP handles skip the completion port on success.

        See @ref skip_on_success_mode for the choices and what the mode
        means for handles passed to other code. Applies to the IOCP
        backend only.
    */
    skip_on_success_mode skip_on_success = skip_on_success_mode::automatic;

    /** Enable IORING_SETUP_SQPOLL on the io_uring backend.

        With SQPOLL, the kernel forks a thread that busy-polls the
        submission ring. Submission becomes a userspace-only memory
        store, which eliminates the `io_uring_enter` syscall on the submit
        path. Most useful for sustained traffic. Idle thread parks
        after `sq_thread_idle_ms` of no activity.

        Independent of `locking`. Default: off.

        Ignored on non-io_uring backends.
    */
    bool enable_sqpoll = false;

    /** SQ-poll idle timeout in milliseconds.

        After this many ms of no submissions, the kernel polling
        thread sleeps. The next submit re-wakes it via SQ_WAKEUP. 0
        means use the kernel default (1ms). Recommended for bursty
        workloads: 100-1000ms (avoids park/unpark thrash).

        Ignored unless `enable_sqpoll` is true. Ignored on
        non-io_uring backends.
    */
    unsigned sq_thread_idle_ms = 0;

    /** Pin the SQ-poll kernel thread to this CPU.

        -1 means do not pin (kernel scheduler picks). Pinning off
        the dispatch core is recommended on latency-sensitive
        deployments to avoid cache contention.

        Ignored unless `enable_sqpoll` is true. Ignored on
        non-io_uring backends.
    */
    int sq_thread_cpu = -1;
};

namespace detail {
class timer_service;

/** Return the hint used for performance tuning: the lockless tiers are
    single-threaded, so their effective hint is 1 whatever the caller passed.
*/
inline unsigned
effective_concurrency_hint(
    io_context_options const& opts, unsigned hint) noexcept
{
    return opts.locking == locking_mode::safe ? hint : 1u;
}
} // namespace detail

/** Runs asynchronous operations and owns the I/O backend that drives them.

    The `io_context` provides an execution environment for async
    operations. It maintains a queue of pending work items and
    processes them when `run()` is called.

    The default and unsigned constructors select the platform's
    native backend:
    - Windows: IOCP
    - Linux: epoll
    - BSD/macOS: kqueue
    - Other POSIX: select

    The template constructor accepts a backend tag value to
    choose a specific backend at compile time:

    @par Example
    @par !example construct

    @pre The context must outlive every operation posted or dispatched
    through its executor. No thread may be executing a run variant when
    the context is destroyed. Posting to the context
        concurrently with, or after, its destruction is undefined
        behavior. For a safe teardown, first stop submitting new work.
        Then let every `run()` call return; each returns once no
        outstanding work remains. Finally join the threads that ran the
        loop. Only then destroy the context. Work started with
        `capy::run` / `capy::run_async` is work-tracked, so a normal
        `run()` completion already waits for it. Destroying the context
        abandons every coroutine still suspended in it (see
        @ref ~io_context).

    @par Memory
    The storage behind a closed socket, acceptor or timer is kept for
    reuse rather than freed. A burst of connections therefore leaves
    the context holding memory for the burst's peak until the context
    is destroyed. A server facing connection floods bounds that peak by
    capping concurrent connections.

    @par Exception Safety
    A context that constructs is usable. The infrastructure its backend
    needs — the completion port, the ring, the reactor's wakeup channel
    — is created during construction. A system that refuses it therefore
    throws from the constructor rather than from the first operation.
    The failed construction leaves nothing open.

    An operation that completes resumes its coroutine through the
    executor the coroutine awaited it on. If that executor's `post` or
    `dispatch` throws, `std::terminate` is called.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Safe, unless the context was constructed with a
    lockless @ref io_context_options::locking tier (`unsafe_io` or
    `unsafe`). Then a single thread must drive it.

    @see @ref epoll_t, @ref select_t, @ref kqueue_t, @ref iocp_t
*/
class BOOST_COROSIO_DECL io_context : public capy::execution_context
{
    /// Reject invalid options before the backend is constructed.
    void apply_options_pre_(io_context_options const& opts);

    /** Create the blocking-I/O thread pool, apply runtime tuning to the
        scheduler and finish bringing the backend up. The tail of every
        options constructor. The backend infrastructure whose setup reads
        these options is created here, so a failure to create it throws
        from the constructor. */
    void apply_options_post_(
        io_context_options const& opts, unsigned concurrency_hint);

    /** Create the blocking-I/O thread pool and apply only the decomposed
        threading configuration (locking tiers), then finish bringing the
        backend up. The tail of every plain constructor. Unlike the
        options constructors, it deliberately leaves the reactor budget
        at its defaults rather than engaging the multi-thread
        post-everything heuristic. */
    void apply_threading_(io_context_options const& opts);

protected:
    detail::scheduler* sched_;

    // Resuming a chain installs its frame allocator on the running
    // thread; a run call puts back what it found, so a coroutine created
    // afterwards never reaches a resource that died with those frames.
    struct frame_allocator_restore
    {
        std::pmr::memory_resource* saved =
            capy::get_current_frame_allocator();

        frame_allocator_restore() = default;
        frame_allocator_restore(frame_allocator_restore const&) = delete;
        frame_allocator_restore&
        operator=(frame_allocator_restore const&) = delete;

        ~frame_allocator_restore()
        {
            capy::set_current_frame_allocator(saved);
        }
    };

public:
    /** Dispatches and posts work to this context; see the
        executor_type definition below. */
    class executor_type;

    /** Construct with default concurrency and platform backend.

        Uses `std::thread::hardware_concurrency()` (floored to 1, in
        case it reports 0) as the concurrency hint, and the default
        @ref locking_mode::safe tier. Select a lockless tier via
        @ref io_context_options::locking.

        @throws std::system_error If the backend's infrastructure
            could not be created.
    */
    io_context();

    /** Construct with a concurrency hint and platform backend.

        @param concurrency_hint Hint for the number of threads
            that calls `run()`.

        @throws std::system_error If the backend's infrastructure
            could not be created.
    */
    explicit io_context(unsigned concurrency_hint);

    /** Construct with runtime tuning options and platform backend.

        @param opts Runtime options controlling scheduler and
            service behavior.
        @param concurrency_hint Hint for the number of threads
            that calls `run()`.

        @throws std::invalid_argument If `opts.thread_pool_size` is
            less than 1 (POSIX), `opts.max_events_per_poll` is outside
            the range its member documents, or `opts.inline_budget_max`
            exceeds `INT_MAX`.

        @throws std::system_error If the backend's infrastructure
            could not be created.
    */
    explicit io_context(
        io_context_options const& opts,
        unsigned concurrency_hint = std::thread::hardware_concurrency());

    /** Construct with an explicit backend tag.

        @tparam Backend A backend tag type that provides a static
            `construct(capy::execution_context&, unsigned)` factory
            used to build the scheduler.

        @param backend The backend tag value selecting the I/O
            multiplexer (e.g. `corosio::epoll`).
        @param concurrency_hint Hint for the number of threads
            that calls `run()`.

        @throws std::system_error If the backend's infrastructure
            could not be created.
    */
    template<class Backend>
        requires requires { Backend::construct; }
    explicit io_context(
        [[maybe_unused]] Backend backend,
        unsigned concurrency_hint = std::thread::hardware_concurrency())
        : capy::execution_context(this)
        , sched_(nullptr)
    {
        sched_ = &Backend::construct(*this, concurrency_hint);
        // Apply threading config only (locking tier). Unlike the options
        // ctor, the plain path leaves the reactor budget at its defaults.
        apply_threading_(io_context_options{});
    }

    /** Construct with an explicit backend tag and runtime options.

        @tparam Backend A backend tag type that provides a static
            `construct(capy::execution_context&, unsigned)` factory
            used to build the scheduler.

        @param backend The backend tag value selecting the I/O
            multiplexer (e.g. `corosio::epoll`).
        @param opts Runtime options controlling scheduler and
            service behavior.
        @param concurrency_hint Hint for the number of threads
            that calls `run()`.

        @throws std::invalid_argument If `opts.thread_pool_size` is
            less than 1 (POSIX), `opts.max_events_per_poll` is outside
            the range its member documents, or `opts.inline_budget_max`
            exceeds `INT_MAX`.

        @throws std::system_error If the backend's infrastructure
            could not be created.
    */
    template<class Backend>
        requires requires { Backend::construct; }
    explicit io_context(
        [[maybe_unused]] Backend backend,
        io_context_options const& opts,
        unsigned concurrency_hint = std::thread::hardware_concurrency())
        : capy::execution_context(this)
        , sched_(nullptr)
    {
        apply_options_pre_(opts);
        // Effective hint (1 for lockless tiers); see effective_concurrency_hint.
        unsigned const eff =
            detail::effective_concurrency_hint(opts, concurrency_hint);
        sched_ = &Backend::construct(*this, eff);
        apply_options_post_(opts, eff);
    }

    /** Destroy the context, its services and the coroutines it holds.

        The destructor stops the loop and destroys every service. Each
        coroutine suspended in an operation of this context, or posted to
        it and not yet resumed, is abandoned. Its chain is unwound from
        the top, on the executor of the chain's owner (see
        `capy::coro_chain`). The precondition below makes that executor this
        context's, so the unwind runs during this destruction.

        @pre No thread is executing a run variant.

        @pre No work crosses into another execution context. A chain
            held here must be owned on this context. No frame of a chain
            owned elsewhere may own I/O objects of this context, or wait
            on a primitive that a chain held here owns. Such a chain's
            unwind would run on the other context after this one is gone,
            whatever the order of destruction. Stop such work and run both
            contexts until it ends before destroying either.

        @note Every service gives up its work while the services shut
            down, so nothing is left when they are destroyed. Work posted
            after that anyway, for example from a service's destructor, is
            abandoned while the services are being destroyed. Its
            destructors must not use any service.
    */
    ~io_context();

    /// Copy construction is disabled; the context owns its services.
    io_context(io_context const&) = delete;
    /// Copy assignment is disabled; the context owns its services.
    io_context& operator=(io_context const&) = delete;

    /** Return an executor for this context.

        The returned executor can be used to dispatch coroutines
        and post work items to this context.

        @return An executor associated with this context.
    */
    inline executor_type get_executor() const noexcept;

    /** Signal the context to stop processing.

        This causes `run()` to return as soon as possible. Any pending
        work items remain queued.

        On Windows, queued work may still run after `stop()`: each
        `run()` call sees the stop only when it reaches the stop's wakeup.

        @throws std::system_error on Windows if the wakeup cannot be
            queued, which leaves blocked `run()` callers unable to wake
            until a later call succeeds.
    */
    void stop()
    {
        sched_->stop();
    }

    /** Return whether the context stopped.

        @return `true` after a call to `stop()` with no later
            call to `restart()`.
    */
    bool stopped() const noexcept
    {
        return sched_->stopped();
    }

    /** Restart the context after being stopped.

        This function must be called before `run()` can be called
        again after a call to `stop()`.
    */
    void restart()
    {
        sched_->restart();
    }

    /** Process all pending work items.

        This function blocks until it executes all pending work items,
        or until `stop()` is called. The context is stopped
        when there is no more outstanding work.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @return The number of handlers executed.
    */
    std::size_t run()
    {
        frame_allocator_restore restore;
        return sched_->run();
    }

    /** Process at most one pending work item.

        This function blocks until it executes one work item
        or `stop()` is called. The context is stopped when there
        is no more outstanding work.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @return The number of handlers executed (0 or 1).
    */
    std::size_t run_one()
    {
        frame_allocator_restore restore;
        return sched_->run_one();
    }

    /** Process work items for the specified duration.

        This function blocks until it has executed work items for the
        specified duration, or until `stop()` is called. The context
        is stopped when there is no more outstanding work.

        A duration of zero or less returns 0 at once, without running
        any work or stopping the context.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @param rel_time The duration for which to process work.

        @return The number of handlers executed.
    */
    template<class Rep, class Period>
    static std::chrono::steady_clock::time_point
    saturate_deadline(std::chrono::duration<Rep, Period> const& rel_time)
    {
        using clock        = std::chrono::steady_clock;
        using dur          = clock::duration;
        using dsec         = std::chrono::duration<double>;
        auto const now     = clock::now();
        auto const max_rel = (clock::time_point::max)() - now;
        if (dsec(rel_time) >= dsec(max_rel))
            return (clock::time_point::max)();
        auto const d = std::chrono::duration_cast<dur>(rel_time);
        if (d >= max_rel)
            return (clock::time_point::max)();
        return now + d;
    }

    template<class Rep, class Period>
    std::size_t run_for(std::chrono::duration<Rep, Period> const& rel_time)
    {
        if (!(rel_time > std::chrono::duration<Rep, Period>::zero()))
            return 0;
        return run_until(saturate_deadline(rel_time));
    }

    /** Process work items until the specified time.

        This function blocks until the specified time is reached
        or `stop()` is called. The context is stopped when there
        is no more outstanding work.

        A time that has already passed returns 0 at once, without
        running any work or stopping the context.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @param abs_time The time point until which to process work.

        @return The number of handlers executed.
    */
    template<class Clock, class Duration>
    std::size_t
    run_until(std::chrono::time_point<Clock, Duration> const& abs_time)
    {
        std::size_t n = 0;
        while (run_one_until(abs_time))
            if (n != (std::numeric_limits<std::size_t>::max)())
                ++n;
        return n;
    }

    /** Process at most one work item for the specified duration.

        This function blocks until it executes one work item,
        the specified duration has elapsed, or `stop()` is called.
        The context is stopped when there is no more outstanding work.

        A duration of zero or less returns 0 at once, without running
        any work or stopping the context.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @param rel_time The duration for which the call may block.

        @return The number of handlers executed (0 or 1).
    */
    template<class Rep, class Period>
    std::size_t run_one_for(std::chrono::duration<Rep, Period> const& rel_time)
    {
        if (!(rel_time > std::chrono::duration<Rep, Period>::zero()))
            return 0;
        return run_one_until(saturate_deadline(rel_time));
    }

    /** Process at most one work item until the specified time.

        This function blocks until it executes one work item,
        the specified time is reached, or `stop()` is called.
        The context is stopped when there is no more outstanding work.

        A time that has already passed returns 0 at once, without
        running any work or stopping the context.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @param abs_time The time point until which the call may block.

        @return The number of handlers executed (0 or 1).
    */
    template<class Clock, class Duration>
    std::size_t
    run_one_until(std::chrono::time_point<Clock, Duration> const& abs_time)
    {
        frame_allocator_restore restore;
        typename Clock::time_point now = Clock::now();
        while (now < abs_time)
        {
            auto rel_time = abs_time - now;
            if (rel_time > std::chrono::seconds(1))
                rel_time = std::chrono::seconds(1);

            std::size_t s = sched_->wait_one(
                static_cast<long>(
                    std::chrono::ceil<std::chrono::microseconds>(rel_time)
                        .count()));

            if (s || stopped())
                return s;

            now = Clock::now();
        }
        return 0;
    }

    /** Process all ready work items without blocking.

        This function executes all work items that are ready to run
        without blocking for more work. The context is stopped
        when there is no more outstanding work.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @return The number of handlers executed.
    */
    std::size_t poll()
    {
        frame_allocator_restore restore;
        return sched_->poll();
    }

    /** Process at most one ready work item without blocking.

        This function executes at most one work item that is ready
        to run without blocking for more work. The context is
        stopped when there is no more outstanding work.

        @throws std::system_error if waiting on the operating system's
            event demultiplexer fails other than by interruption or
            another transient condition; the context can no longer
            dispatch work. On Windows, also if a wakeup needed to
            stop the context cannot be queued.

        @note The context must be restarted with `restart()` before
            calling this function again after it returns.

        @return The number of handlers executed (0 or 1).
    */
    std::size_t poll_one()
    {
        frame_allocator_restore restore;
        return sched_->poll_one();
    }
};

/** Dispatches and posts work to an I/O context.

    The executor provides the interface for posting work items and
    dispatching coroutines to the associated context. It satisfies
    the `capy::Executor` concept.

    Executors are lightweight handles that can be copied and compared
    for equality. Two executors compare equal if they refer to the
    same context.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Safe.
*/
class io_context::executor_type
{
    io_context* ctx_ = nullptr;

public:
    /** Constructs an executor not associated with any context. */
    executor_type() = default;

    /** Construct an executor from a context.

        @param ctx The context to associate with this executor.
    */
    explicit executor_type(io_context& ctx) noexcept : ctx_(&ctx) {}

    /** Return a reference to the associated execution context.

        @return Reference to the context.
    */
    io_context& context() const noexcept
    {
        return *ctx_;
    }

    /** Check if the current thread is running this executor's context.

        @return `true` if `run()` is being called on this thread.
    */
    bool running_in_this_thread() const noexcept
    {
        // The innermost scheduler answers the common case without a
        // virtual call or a frame walk.
        return detail::current_running_scheduler() == ctx_->sched_ ||
            ctx_->sched_->running_in_this_thread();
    }

    /** Informs the executor that work is beginning.

        Must be paired with `on_work_finished()`.
    */
    void on_work_started() const noexcept
    {
        ctx_->sched_->work_started();
    }

    /** Informs the executor that work has completed.

        @pre A preceding call to `on_work_started()` on an equal executor.
    */
    void on_work_finished() const noexcept
    {
        ctx_->sched_->work_finished();
    }

    /** Dispatch a coroutine chain.

        Returns a handle for symmetric transfer. If called from
        within `run()`, returns `c.release_handle()`. Otherwise posts `c` for
        later execution and returns `std::noop_coroutine()`.

        @param c The coroutine chain to dispatch.

        @return A handle for symmetric transfer or `std::noop_coroutine()`.

        @pre The associated context must outlive this call. Dispatching
            concurrently with, or after, the context's destruction is
            undefined behavior.
    */
    std::coroutine_handle<> dispatch(capy::coro_chain&& c) const
    {
        if (running_in_this_thread())
            return c.release_handle();
        post(std::move(c));
        return std::noop_coroutine();
    }

    /** Post a work item for deferred execution.

        Enqueues `w` directly on the scheduler's ready queue.
        No heap allocation occurs. Because `capy::coro_chain` inherits
        from `capy::work_item`, coroutine chains bind directly here.

        @param w The work item to enqueue.

        @pre The associated context must outlive this call. Posting
            concurrently with, or after, the context's destruction is
            undefined behavior.
    */
    void post(capy::work_item&& w) const
    {
        ctx_->sched_->post(std::move(w));
    }

    /** Post a bare coroutine handle for deferred execution.

        Heap-allocates a `scheduler_op` to wrap the handle. A caller
        that owns a `capy::coro_chain` or `capy::work_item` can post
        it directly via the `post(capy::work_item&&)` overload to avoid
        the allocation.

        A handle still queued when the context is torn down is
        destroyed alone, since it carries no owner to unwind its chain
        from. Post a coroutine that another frame awaits through the
        `post(capy::work_item&&)` overload.

        @param h The coroutine handle to post.

        @pre The associated context must outlive this call. Posting
            concurrently with, or after, the context's destruction is
            undefined behavior.

        @pre Nothing awaits `h`.
    */
    void post(std::coroutine_handle<> h) const
    {
        ctx_->sched_->post(h);
    }

    /** Compare two executors for equality.

        @return `true` if both executors refer to the same context.
    */
    bool operator==(executor_type const& other) const noexcept
    {
        return ctx_ == other.ctx_;
    }

    /** Compare two executors for inequality.

        @return `true` if the executors refer to different contexts.
    */
    bool operator!=(executor_type const& other) const noexcept
    {
        return ctx_ != other.ctx_;
    }
};

inline io_context::executor_type
io_context::get_executor() const noexcept
{
    return executor_type(const_cast<io_context&>(*this));
}

} // namespace boost::corosio

#endif // BOOST_COROSIO_IO_CONTEXT_HPP
