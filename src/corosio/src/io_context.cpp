//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/backend.hpp>
#include <boost/corosio/detail/thread_pool.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <thread>

#if BOOST_COROSIO_HAS_EPOLL
#include <boost/corosio/native/detail/epoll/epoll_scheduler.hpp>
#include <sys/epoll.h>
#endif

#if BOOST_COROSIO_HAS_SELECT
#include <boost/corosio/native/detail/select/select_scheduler.hpp>
#endif

#if BOOST_COROSIO_HAS_KQUEUE
#include <boost/corosio/native/detail/kqueue/kqueue_scheduler.hpp>
#endif

#if BOOST_COROSIO_HAS_URING
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#endif

namespace boost::corosio {

namespace detail {

void
do_internal_work_resume(capy::work_node* p)
{
    (*static_cast<scheduler_op*>(p))();
}

} // namespace detail

#if BOOST_COROSIO_HAS_EPOLL
detail::scheduler&
epoll_t::construct(capy::execution_context& ctx, unsigned concurrency_hint)
{
    auto& sched = ctx.make_service<detail::epoll_scheduler>(
        static_cast<int>(concurrency_hint));
    return sched;
}
#endif

#if BOOST_COROSIO_HAS_SELECT
detail::scheduler&
select_t::construct(capy::execution_context& ctx, unsigned concurrency_hint)
{
    auto& sched = ctx.make_service<detail::select_scheduler>(
        static_cast<int>(concurrency_hint));
    return sched;
}
#endif

#if BOOST_COROSIO_HAS_KQUEUE
detail::scheduler&
kqueue_t::construct(capy::execution_context& ctx, unsigned concurrency_hint)
{
    auto& sched = ctx.make_service<detail::kqueue_scheduler>(
        static_cast<int>(concurrency_hint));
    return sched;
}
#endif

#if BOOST_COROSIO_HAS_IOCP
detail::scheduler&
iocp_t::construct(capy::execution_context& ctx, unsigned concurrency_hint)
{
    auto& sched = ctx.make_service<detail::win_scheduler>(
        static_cast<int>(concurrency_hint));
    return sched;
}
#endif

#if BOOST_COROSIO_HAS_URING
detail::scheduler&
uring_t::construct(capy::execution_context& ctx, unsigned concurrency_hint)
{
    auto& sched = ctx.make_service<detail::uring_scheduler>(
        static_cast<int>(concurrency_hint));
    return sched;
}
#endif

namespace {

// Reject options that construct() would otherwise act on.
void
check_options([[maybe_unused]] io_context_options const& opts)
{
#if BOOST_COROSIO_POSIX
    if (opts.thread_pool_size < 1)
        throw std::invalid_argument("thread_pool_size must be at least 1");
#endif
#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_KQUEUE || \
    BOOST_COROSIO_HAS_SELECT || BOOST_COROSIO_HAS_URING || \
    BOOST_COROSIO_HAS_IOCP
    // The scheduler narrows these to int.
    constexpr auto int_max =
        static_cast<unsigned>((std::numeric_limits<int>::max)());
#if BOOST_COROSIO_HAS_EPOLL
    // Larger than epoll_wait accepts, which would fail every wait.
    constexpr auto max_events =
        static_cast<unsigned>(int_max / sizeof(epoll_event));
    if (opts.max_events_per_poll < 1 || opts.max_events_per_poll > max_events)
        throw std::invalid_argument(
            "max_events_per_poll must be in "
            "[1, INT_MAX / sizeof(epoll_event)]");
#elif BOOST_COROSIO_HAS_KQUEUE || BOOST_COROSIO_HAS_SELECT
    if (opts.max_events_per_poll < 1 || opts.max_events_per_poll > int_max)
        throw std::invalid_argument(
            "max_events_per_poll must be in [1, INT_MAX]");
#endif
    if (opts.inline_budget_max > int_max)
        throw std::invalid_argument(
            "inline_budget_max must be in [0, INT_MAX]");
#endif
}

// Create the shared pool that runs blocking file and DNS work. Runs
// after construct() so the pool is newer than the scheduler its work
// items post completions to: services shut down newest first, and the
// pool must join its workers while that scheduler can still drain what
// the last of them posted. Only the service is built here; its workers
// wait for a first post, so a context that hands off no blocking work
// carries no thread for the pool it holds.
//
// Every io_context constructor has to reach here, and reach it before
// anything can call thread_pool_ref::get(): that is what keeps the
// binding from ever constructing a pool on an initiator's thread, and
// make_service throws on a duplicate if get() got there first.
void
create_thread_pool(
    capy::execution_context& ctx,
    [[maybe_unused]] io_context_options const& opts)
{
#if BOOST_COROSIO_POSIX
    ctx.make_service<detail::thread_pool>(opts.thread_pool_size);
#else
    // thread_pool_size is a POSIX file-service option; the IOCP
    // backend uses the pool for DNS alone.
    ctx.make_service<detail::thread_pool>();
#endif
}

// Map the locking tier to the scheduler's threading facilities. one_thread is
// set only for the lockless tiers, where a single run thread is guaranteed.
//
// IOCP optimization notes (for future maintainers):
// - win_mutex wraps SRWLOCK (8 bytes, SRWLOCK_INIT, zero init/destroy syscalls)
//   rather than CRITICAL_SECTION (40 bytes, where passing 0x80000000 to
//   InitializeCriticalSectionAndSpinCount sets the low 24-bit spin count to 0).
// - win_scheduler isolates read-only iocp_/timers_/afd_poller_ (cache line 1)
//   from hot atomic work counters outstanding_work_/pending_io_ (cache line 2,
//   alignas(64)) and control flags dispatch_required_/stopped_ (cache line 3,
//   alignas(64)). In isolated 4-round ABBA Release+LTO benchmarks, this
//   eliminated cross-core false sharing on io_context/multithreaded/8
//   (1,112,044 -> 1,264,673 ops/s, +13.73%) and io_context/concurrent/4
//   (1,381,012 -> 1,413,079 ops/s, +2.32%).
// - In locking_mode::unsafe (scheduler_locking == false), cross-thread post() is
//   disallowed by contract, so win_scheduler::post(capy::work_item&&) pushes to
//   a userspace capy::work_queue (fast_ops_) instead of issuing a
//   PostQueuedCompletionStatus + GetQueuedCompletionStatus syscall pair per
//   work item. do_one_wait() polls GQCS(..., 0) every 64 fast_ops_ items,
//   whether or not I/O is pending, so reposting coroutines cannot starve what
//   arrives through the port: completed kernel I/O, expired timers, lookups
//   and posted handles.
// - In locking_mode::safe, post() and stop() continue to route through
//   PostQueuedCompletionStatus so multi-threaded wakeups and fault-injection
//   tests (test/unit/fault/iocp_faults.cpp) preserve exact kernel semantics.
detail::scheduler::threading_config
make_threading_config(io_context_options const& opts)
{
    detail::scheduler::threading_config cfg;
    cfg.scheduler_locking  = opts.locking != locking_mode::unsafe;
    cfg.reactor_io_locking = opts.locking == locking_mode::safe;
    cfg.one_thread         = opts.locking != locking_mode::safe;
    return cfg;
}

// Apply runtime tuning after construction. `concurrency_hint` is the effective
// hint (normalized to 1 for lockless tiers). Budget heuristic: with default
// budgets and hint > 1, disable the inline-completion fast path so multi-thread
// runs post everything for cross-thread work-stealing. On IOCP that also keeps
// an automatic skip-on-success mode off, since it pays only with a budget.
void
apply_scheduler_options(
    [[maybe_unused]] detail::scheduler& sched,
    [[maybe_unused]] io_context_options const& opts,
    [[maybe_unused]] unsigned concurrency_hint)
{
    sched.configure_threading(make_threading_config(opts));

    // Detect "user kept the defaults" by comparing all three to the
    // io_context-options-defined struct defaults.
    [[maybe_unused]] io_context_options const defaults;
    [[maybe_unused]] bool const budget_at_defaults =
        opts.inline_budget_initial == defaults.inline_budget_initial &&
        opts.inline_budget_max == defaults.inline_budget_max &&
        opts.unassisted_budget == defaults.unassisted_budget;

#if BOOST_COROSIO_HAS_IOCP
    {
        unsigned const budget = budget_at_defaults && concurrency_hint > 1
            ? 0u
            : opts.inline_budget_max;
        bool const skip =
            opts.skip_on_success == skip_on_success_mode::enabled ||
            (opts.skip_on_success == skip_on_success_mode::automatic &&
             budget > 0);
        if (auto* win = dynamic_cast<detail::win_scheduler*>(&sched))
            win->configure_completions(budget, skip);
    }
#endif

#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_KQUEUE || \
    BOOST_COROSIO_HAS_SELECT
    // dynamic_cast — when io_uring is also linked, the runtime probe may
    // have selected uring_scheduler instead of a reactor_scheduler.
    if (auto* reactor = dynamic_cast<detail::reactor_scheduler*>(&sched))
    {
        unsigned init = opts.inline_budget_initial;
        unsigned max  = opts.inline_budget_max;
        unsigned ua   = opts.unassisted_budget;

        if (budget_at_defaults && concurrency_hint > 1)
        {
            // Multi-thread default: disable budget (post-everything).
            init = 0;
            max  = 0;
            ua   = 0;
        }

        reactor->configure_reactor(opts.max_events_per_poll, init, max, ua);
    }
#endif

#if BOOST_COROSIO_HAS_URING
    if (auto* uring_sched = dynamic_cast<detail::uring_scheduler*>(&sched))
    {
        uring_sched->configure_inline_budget(opts.inline_budget_max);
        if (opts.enable_sqpoll)
            uring_sched->configure_sqpoll(
                true, opts.sq_thread_idle_ms, opts.sq_thread_cpu);
    }
#endif
}

// Bring up backend infrastructure whose setup depends on the options
// applied above. Runs last in every constructor: an io_context that
// constructs is usable, so a kernel that refuses the infrastructure is
// reported from the constructor and not from the first operation.
void
finish_construction([[maybe_unused]] detail::scheduler& sched)
{
#if BOOST_COROSIO_HAS_URING
    if (auto* uring_sched = dynamic_cast<detail::uring_scheduler*>(&sched))
        uring_sched->init_ring();
#endif
}

detail::scheduler&
construct_default(capy::execution_context& ctx, unsigned concurrency_hint)
{
#if BOOST_COROSIO_HAS_IOCP
    return iocp_t::construct(ctx, concurrency_hint);
#elif BOOST_COROSIO_HAS_EPOLL
    return epoll_t::construct(ctx, concurrency_hint);
#elif BOOST_COROSIO_HAS_KQUEUE
    return kqueue_t::construct(ctx, concurrency_hint);
#elif BOOST_COROSIO_HAS_SELECT
    return select_t::construct(ctx, concurrency_hint);
#endif
}

} // anonymous namespace

io_context::io_context()
    : io_context(std::max(1u, std::thread::hardware_concurrency()))
{
}

io_context::io_context(unsigned concurrency_hint)
    : capy::execution_context(this)
    , sched_(&construct_default(*this, concurrency_hint))
{
    // Threading config only; the plain path leaves the reactor budget at its
    // defaults (no options-ctor budget heuristic).
    apply_threading_(io_context_options{});
}

io_context::io_context(
    io_context_options const& opts_in, unsigned concurrency_hint)
    : capy::execution_context(this)
    , sched_(nullptr)
{
    apply_options_pre_(opts_in);
    // Computed before construct_default so IOCP's completion port is created
    // with the effective concurrency.
    unsigned const eff =
        detail::effective_concurrency_hint(opts_in, concurrency_hint);
    sched_ = &construct_default(*this, eff);
    apply_options_post_(opts_in, eff);
}

void
io_context::apply_options_pre_(io_context_options const& opts)
{
    check_options(opts);
}

void
io_context::apply_options_post_(
    io_context_options const& opts_in, unsigned concurrency_hint)
{
    create_thread_pool(*this, opts_in);
    apply_scheduler_options(*sched_, opts_in, concurrency_hint);
    finish_construction(*sched_);
}

void
io_context::apply_threading_(io_context_options const& opts_in)
{
    create_thread_pool(*this, opts_in);
    sched_->configure_threading(make_threading_config(opts_in));
    finish_construction(*sched_);
}

io_context::~io_context()
{
    shutdown();
    destroy();
}

} // namespace boost::corosio
