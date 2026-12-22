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

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SCHEDULER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SCHEDULER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/detail/scheduler.hpp>
#include <system_error>

#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/capy/ex/work.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>

#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_timers.hpp>
#include <boost/corosio/detail/timer_service.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/detail/except.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

namespace boost::corosio::detail {

// Forward declarations
struct overlapped_op;
class win_timers;
class win_afd_poller;

namespace iocp {
struct scheduler_context;
} // namespace iocp

BOOST_COROSIO_MSVC_WARNING_PUSH
BOOST_COROSIO_MSVC_WARNING_DISABLE(4324) // structure was padded due to alignment specifier

class BOOST_COROSIO_DECL win_scheduler final
    : public scheduler
{
public:
    inline win_scheduler(
        capy::execution_context& ctx, int concurrency_hint = -1);
    inline ~win_scheduler();
    win_scheduler(win_scheduler const&)            = delete;
    win_scheduler& operator=(win_scheduler const&) = delete;

    inline void shutdown() override;
    inline void post(std::coroutine_handle<> h) const override;
    inline void post(scheduler_op* h) const override;
    inline void post(capy::work_item&&) const override;
    inline bool running_in_this_thread() const noexcept override;
    inline void stop() override;
    inline bool stopped() const noexcept override;
    inline void restart() override;
    inline std::size_t run() override;
    inline std::size_t run_one() override;
    inline std::size_t wait_one(long usec) override;
    inline std::size_t poll() override;
    inline std::size_t poll_one() override;

    void* native_handle() const noexcept
    {
        return iocp_;
    }

    inline void work_started() noexcept override;
    inline void work_finished() noexcept override;

    void configure_threading(threading_config cfg) noexcept override
    {
        scheduler_locking_disabled_ = !cfg.scheduler_locking;
        io_locking_enabled_         = cfg.reactor_io_locking;
        dispatch_mutex_.set_enabled(cfg.scheduler_locking);
    }

    /// Return true when scheduler locking is disabled (fully-lockless tier).
    bool scheduler_locking_disabled() const noexcept override
    {
        return scheduler_locking_disabled_;
    }

    /// Return true when per-object I/O locking is enabled (`locking_mode::safe`).
    bool io_locking_enabled() const noexcept
    {
        return io_locking_enabled_;
    }

    /** Signal that an overlapped I/O operation is now pending.
        Coordinates with do_one() via the ready_ CAS protocol. */
    inline void on_pending(overlapped_op* op) const;

    /** Post an immediate completion with pre-stored results.
        Used for sync errors and noop paths. */
    inline void
    on_completion(overlapped_op* op, DWORD error, DWORD bytes) const;

    /** Set the inline completion budget and the skip-on-success choice.

        @param budget_max Inline completions each dispatched handler
            may run; zero queues every result.
        @param skip_on_success Whether the services put the handles
            they open in `FILE_SKIP_COMPLETION_PORT_ON_SUCCESS` mode.
    */
    void
    configure_completions(unsigned budget_max, bool skip_on_success) noexcept
    {
        inline_budget_max_ = static_cast<int>(budget_max);
        skip_on_success_   = skip_on_success;
        apply_sweep_env();
    }

    // EXPERIMENT ONLY: COROSIO_IOCP_SWEEP="skip=0,budget=16,wmax=N,rmax=N,bytecap=N"
    void apply_sweep_env() noexcept
    {
        char buf[256];
        DWORD n = ::GetEnvironmentVariableA("COROSIO_IOCP_SWEEP", buf, sizeof(buf));
        if (n == 0 || n >= sizeof(buf))
            return;
        char* p = buf;
        while (*p)
        {
            char* key = p;
            while (*p && *p != '=')
                ++p;
            if (!*p)
                break;
            *p++ = 0;
            unsigned long v = std::strtoul(p, &p, 10);
            if (*p == ',')
                ++p;
            if (!std::strcmp(key, "skip"))
                skip_on_success_ = v != 0;
            else if (!std::strcmp(key, "budget"))
                inline_budget_max_ = static_cast<int>(v);
            else if (!std::strcmp(key, "wmax"))
                inline_write_max_ = v;
            else if (!std::strcmp(key, "rmax"))
                inline_read_max_ = v;
            else if (!std::strcmp(key, "bytecap"))
                inline_bytes_max_ = v;
        }
    }

    /// Return true if services should set skip-on-success on handles they open.
    bool skip_on_success() const noexcept
    {
        return skip_on_success_;
    }

    /** Consume one unit of the calling thread's inline budget.

        @return `true` if this thread runs this scheduler and had
            budget left; `false` otherwise.
    */
    inline bool
    try_consume_inline_budget(DWORD bytes, bool is_read) const noexcept;

    /** Complete an operation that succeeded without queuing a packet.

        The handle is in skip-on-success mode, so nothing else will
        deliver the result. Within the calling thread's inline budget
        the awaiting coroutine is returned for symmetric transfer;
        otherwise the result is queued to the port.

        @par Preconditions
        The caller started work for the operation and set its
        keepalive. `Op::finish` resumes nothing and requires the
        keepalive already taken.

        @param op The operation, issued on a skip-on-success handle.
        @param bytes The byte count the call reported.

        @return The coroutine to resume, or `std::noop_coroutine()`.
    */
    template<class Op>
    std::coroutine_handle<> complete_now(Op& op, DWORD bytes) noexcept
    {
        if (!try_consume_inline_budget(bytes, op.is_read))
        {
            on_completion(&op, 0, bytes);
            return std::noop_coroutine();
        }
        op.store_result(bytes, 0);
        // Cannot reach zero: the handler running on this thread holds work.
        work_finished();
        auto keep = std::move(op.object_ref_);
        return Op::finish(&op);
    }

    // Timer service integration
    inline void update_timeout();

private:
    inline void on_timer_service_attached(timer_service& svc) override;

    /// Destroy every packet and deferred entry still queued, without
    /// running them; stops once the port is empty.
    inline void sweep_port() noexcept;

    // Posts an allocated wrapper when PQCS fails, which survives the
    // caller and preserves work_item ownership for teardown.
    inline void post_deferred(capy::work_item&& w) const;

    inline static void on_timer_changed(void* ctx);
    inline static unsigned long
    timer_timeout_ms(timer_service& svc, unsigned long timeout_ms) noexcept;
    inline void post_deferred_completions(op_queue& ops);

    // Set stopped_ and post the shutdown packet; returns the Win32
    // error of a failed post, or 0.
    inline unsigned long post_stop() noexcept;

    // Post the shutdown packet unless one is in flight; returns the
    // Win32 error of a failed post, or 0.
    inline unsigned long post_wakeup() noexcept;

    // Retry a recorded wakeup that could not be queued, throwing if
    // the retry fails too.
    inline void report_stop_failure();

    // Record a failed wakeup for the next run or poll call to retry,
    // then throw it.
    [[noreturn]] inline void throw_wakeup_failure(unsigned long err);
    inline std::size_t
    do_one(unsigned long timeout_ms, iocp::scheduler_context& frame);
    inline std::size_t do_one_wait(unsigned long timeout_ms, bool& took_wake);

    // Hand the packet of a poll request to the poller; returns true if
    // a handler ran.
    inline bool on_poll_request(LPOVERLAPPED ov, unsigned long err);

    // The poller counts its requests in pending_io_.
    friend class win_afd_poller;

    // Cache line 1: read-mostly state after construction/configuration.
    void* iocp_;
    bool scheduler_locking_disabled_ = false;
    bool io_locking_enabled_         = true;
    // A context built without options keeps the defaults of
    // io_context_options, with the automatic mode they imply.
    bool skip_on_success_  = true;
    int inline_budget_max_ = 16;
    unsigned long inline_write_max_ = 0xFFFFFFFFul;
    unsigned long inline_read_max_  = 0xFFFFFFFFul;
    unsigned long inline_bytes_max_ = 0xFFFFFFFFul;

    BOOST_COROSIO_MSVC_WARNING_PUSH
    BOOST_COROSIO_MSVC_WARNING_DISABLE(
        4251) // std::/detail:: members, dll-interface
    std::unique_ptr<win_timers> timers_;
    std::unique_ptr<win_afd_poller> afd_poller_;

    // Cache line 2: hot atomic work counters modified on every I/O submit
    // and completion; isolated from read-only iocp_ and timers_ pointers.
    alignas(64) mutable std::atomic<long> outstanding_work_{0};

    // Packets in flight to the completion port that reference
    // overlapped-op memory: kernel completions owed after a pending
    // submission, plus successful stored-result posts. Shutdown reaps
    // until this is zero before the services free op storage. The
    // run-loop counter cannot serve that role: frames destroyed at
    // teardown never return their work-guard credits.
    mutable std::atomic<long> pending_io_{0};

    // Cache line 3: control flags and deferred/lockless queues.
    alignas(64) mutable std::atomic<long> dispatch_required_{0};
    mutable std::atomic<long> stopped_{0};
    std::atomic<long> stop_event_posted_{0};
    std::atomic<long> stop_failure_{0};
    unsigned fast_streak_ = 0;
    mutable win_mutex dispatch_mutex_;
    mutable op_queue completed_ops_;
    mutable capy::work_queue fast_ops_;
    BOOST_COROSIO_MSVC_WARNING_POP

public:
    /// Return the poller that serves the sockets' and acceptors' waits.
    inline win_afd_poller& afd_poller();
};

BOOST_COROSIO_MSVC_WARNING_POP

/*
    ARCHITECTURE NOTE: Function Pointer Dispatch

    All I/O handles are registered with the IOCP using key_io (0).
    Dispatch happens via the function pointer stored in each scheduler_op.

    When GQCS returns with an OVERLAPPED*, we cast it to scheduler_op*
    and call the function pointer directly - no virtual dispatch.

    The completion_key enum values are used only for internal signals:
      - key_io (0): Normal I/O completion, dispatch via func_
      - key_wake_dispatch (1): Timer wakeup, check dispatch_required_
      - key_shutdown (2): Stop signal
      - key_result_stored (3): Results pre-stored in OVERLAPPED
      - key_posted: Carries a scheduler_op* in the OVERLAPPED pointer
      - key_continuation: Carries a capy::work_node* in the OVERLAPPED pointer
      - key_poll: A socket's poll request, dispatch via the poller
*/

namespace iocp {

// Poll interval (ms) for the one-time shutdown drain loop. Unlike the
// steady-state loop (which blocks indefinitely until a real wake-up),
// the drain must keep re-checking the work count and the deferred
// completion queue to make progress, so it uses a finite wait.
inline constexpr unsigned long shutdown_drain_timeout_ms = 500;

struct BOOST_COROSIO_SYMBOL_VISIBLE scheduler_context
{
    win_scheduler const* key;
    scheduler_context* next;

    /// Inline completions left to the handler this thread is running.
    int inline_budget = 0;
    unsigned long inline_bytes = 0;
};

BOOST_COROSIO_SYMBOL_VISIBLE inline thread_local scheduler_context*
    context_stack = nullptr;

struct thread_context_guard
{
    scheduler_context frame_;
    running_scheduler_guard running_;

    explicit thread_context_guard(win_scheduler const* ctx) noexcept
        : frame_{ctx, context_stack, 0, 0}
        , running_(ctx)
    {
        context_stack = &frame_;
    }

    ~thread_context_guard() noexcept
    {
        context_stack = frame_.next;
    }
};

} // namespace iocp

// The constructor, ~win_scheduler() and afd_poller() are defined at the
// bottom of this header so the unique_ptr<win_afd_poller>'s deleter
// and its operator* see the type complete. The constructor needs it
// to build the poller, and its unwind path to destroy it.

inline void
win_scheduler::post(std::coroutine_handle<> h) const
{
    struct post_handle_handler final : scheduler_op
    {
        std::coroutine_handle<> h_;

        static void do_complete(
            void* owner, scheduler_op* base, std::uint32_t, std::uint32_t)
        {
            auto* self = static_cast<post_handle_handler*>(base);
            auto saved = self->h_;
            delete self;
            if (!owner)
            {
                if (saved && saved != std::noop_coroutine())
                    saved.destroy();
                return;
            }
            saved.resume();
        }

        explicit post_handle_handler(std::coroutine_handle<> h) noexcept
            : scheduler_op(&do_complete)
            , h_(h)
        {
        }
    };

    auto* ph = new post_handle_handler(h);
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    if (!::PostQueuedCompletionStatus(
            iocp_, 0, key_posted, reinterpret_cast<LPOVERLAPPED>(ph)))
    {
        std::lock_guard<win_mutex> lock(dispatch_mutex_);
        completed_ops_.push(ph);
        dispatch_required_.store(1, std::memory_order_release);
    }
}

inline void
win_scheduler::post_deferred(capy::work_item&& w) const
{
    // GCC speculates this do_complete behind every indirect func_ call
    // and flags its delete where the op is a member of another object;
    // only heap-allocated post_handlers ever carry this func_.
    BOOST_COROSIO_GCC_WARNING_PUSH
    BOOST_COROSIO_GCC_WARNING_DISABLE("-Wfree-nonheap-object")
    struct post_handler final : scheduler_op
    {
        capy::work_item w_;

        static void do_complete(
            void* owner, scheduler_op* base, std::uint32_t, std::uint32_t)
        {
            auto* self = static_cast<post_handler*>(base);
            auto w     = std::move(self->w_);
            delete self;
            if (!owner)
            {
                w.reset();
                return;
            }
            w.resume();
        }

        explicit post_handler(capy::work_item&& w) noexcept
            : scheduler_op(&do_complete)
            , w_(std::move(w))
        {
        }
    };
    BOOST_COROSIO_GCC_WARNING_POP

    auto* ph = new post_handler(std::move(w));
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    if (!::PostQueuedCompletionStatus(
            iocp_, 0, key_posted, reinterpret_cast<LPOVERLAPPED>(ph)))
    {
        std::lock_guard<win_mutex> lock(dispatch_mutex_);
        completed_ops_.push(ph);
        dispatch_required_.store(1, std::memory_order_release);
    }
}

inline void
win_scheduler::post(scheduler_op* h) const
{
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    if (!::PostQueuedCompletionStatus(
            iocp_, 0, key_posted, reinterpret_cast<LPOVERLAPPED>(h)))
    {
        std::lock_guard<win_mutex> lock(dispatch_mutex_);
        completed_ops_.push(h);
        dispatch_required_.store(1, std::memory_order_release);
    }
}

inline void
win_scheduler::post(capy::work_item&& w) const
{
    if (!w)
        return;

    if (scheduler_locking_disabled_)
    {
        outstanding_work_.fetch_add(1, std::memory_order_relaxed);
        fast_ops_.push(std::move(w));
        return;
    }

    auto* node = w.release();
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);

    if (!::PostQueuedCompletionStatus(
            iocp_, 0, key_continuation, reinterpret_cast<LPOVERLAPPED>(node)))
    {
        // completed_ops_ is an op_queue and cannot carry an arbitrary work_node,
        // so on the rare PQCS failure fall back to an allocated wrapper.
        // Drop the increment first; post_deferred counts its own.
        outstanding_work_.fetch_sub(1, std::memory_order_relaxed);
        post_deferred(capy::work_item{node});
    }
}

inline bool
win_scheduler::running_in_this_thread() const noexcept
{
    for (auto* c = iocp::context_stack; c != nullptr; c = c->next)
        if (c->key == this)
            return true;
    return false;
}

inline bool
win_scheduler::try_consume_inline_budget(
    DWORD bytes, bool is_read) const noexcept
{
    if (inline_budget_max_ == 0)
        return false;
    if (bytes > (is_read ? inline_read_max_ : inline_write_max_))
        return false;
    for (auto* c = iocp::context_stack; c != nullptr; c = c->next)
    {
        if (c->key == this)
        {
            if (c->inline_budget <= 0 || bytes > c->inline_bytes)
                return false;
            --c->inline_budget;
            c->inline_bytes -= bytes;
            return true;
        }
    }
    return false;
}

inline void
win_scheduler::work_started() noexcept
{
    outstanding_work_.fetch_add(1, std::memory_order_relaxed);
}

inline void
win_scheduler::work_finished() noexcept
{
    if (outstanding_work_.fetch_sub(1, std::memory_order_acq_rel) != 1)
        return;
    auto err = post_stop();
    if (!err)
        return;
    // This path cannot throw. A run call on this thread retries the
    // wakeup on its way out; on any other thread nothing would ever
    // wake the threads blocked without a timeout.
    if (!running_in_this_thread())
        std::terminate();
    stop_failure_.store(static_cast<long>(err), std::memory_order_release);
}

inline void
win_scheduler::on_pending(overlapped_op* op) const
{
    // If the CAS fails (ready_ was already 1), the completer got here first
    // and stored the results — re-post so do_one() can dispatch. The acquire
    // on failure makes those payload writes visible, so the re-posted op
    // carries valid dwError / bytes_transferred.
    //
    // pending_io_ counts the packet that will dispatch this op: on CAS
    // success the kernel's own completion will find ready_ == 1 and
    // dispatch; on CAS failure the kernel's packet was consumed as a
    // skip (uncounted) and the re-post is the dispatching packet. A
    // failed re-post falls back to the deferred queue, which holds the
    // op memory itself — no packet, no count.
    //
    // Counted before the packet can be consumed: once it can, a context
    // whose thread runs it may finish and be destroyed, so this call
    // touches nothing of the scheduler afterwards.
    pending_io_.fetch_add(1, std::memory_order_acq_rel);
    long expected = 0;
    if (op->ready_.compare_exchange_strong(
            expected, 1, std::memory_order_acq_rel, std::memory_order_acquire))
        return;
    if (::PostQueuedCompletionStatus(
            iocp_, 0, key_result_stored, static_cast<LPOVERLAPPED>(op)))
        return;
    std::lock_guard<win_mutex> lock(dispatch_mutex_);
    completed_ops_.push(op);
    dispatch_required_.store(1, std::memory_order_release);
    // Uncounted only once queued, so a shutdown that sees no packet
    // left finds the op in the queue.
    pending_io_.fetch_sub(1, std::memory_order_acq_rel);
}

inline void
win_scheduler::on_completion(overlapped_op* op, DWORD error, DWORD bytes) const
{
    // Synchronous-completion path. Write the payload before the release store
    // to ready_ so the GQCS thread that dequeues the key_result_stored post
    // sees both fields once it observes ready_ == 1.
    op->dwError           = error;
    op->bytes_transferred = bytes;
    op->ready_.store(1, std::memory_order_release);

    // Counted before the packet can be consumed, as in on_pending.
    pending_io_.fetch_add(1, std::memory_order_acq_rel);
    if (::PostQueuedCompletionStatus(
            iocp_, 0, key_result_stored, static_cast<LPOVERLAPPED>(op)))
        return;
    std::lock_guard<win_mutex> lock(dispatch_mutex_);
    completed_ops_.push(op);
    dispatch_required_.store(1, std::memory_order_release);
    // Uncounted only once queued, so a shutdown that sees no packet
    // left finds the op in the queue.
    pending_io_.fetch_sub(1, std::memory_order_acq_rel);
}

inline unsigned long
win_scheduler::post_stop() noexcept
{
    stopped_.store(1, std::memory_order_release);
    return post_wakeup();
}

inline unsigned long
win_scheduler::post_wakeup() noexcept
{
    if (stop_event_posted_.exchange(1, std::memory_order_acq_rel) != 0)
        return 0;
    if (::PostQueuedCompletionStatus(iocp_, 0, key_shutdown, nullptr))
        return 0;
    // A zero last error would read as a wakeup that was queued.
    auto err = ::GetLastError();
    if (err == 0)
        err = ERROR_INVALID_PARAMETER;
    // No packet is in flight, so a later stop retries the wakeup
    // rather than leaving blocked threads asleep for good.
    stop_event_posted_.store(0, std::memory_order_release);
    return err;
}

inline void
win_scheduler::stop()
{
    // The shutdown post is the only thing that wakes a run()/run_one()
    // thread blocked indefinitely in GQCS. With no periodic timeout
    // there is no fallback, so a failed post is reported rather than
    // ignored. It can only fail under resource exhaustion.
    if (auto err = post_stop())
        throw_wakeup_failure(err);
}

inline void
win_scheduler::throw_wakeup_failure(unsigned long err)
{
    // Kept recorded, so a later run or poll call on the stopped context
    // retries the wakeup instead of blocking while work remains.
    stop_failure_.store(static_cast<long>(err), std::memory_order_release);
    detail::throw_system_error(make_err(err));
}

inline void
win_scheduler::report_stop_failure()
{
    if (stop_failure_.load(std::memory_order_relaxed) == 0 ||
        stop_failure_.exchange(0, std::memory_order_acq_rel) == 0 || !stopped())
        return;
    // Other threads may still be blocked waiting for the lost wakeup,
    // so retry it and report only a retry that fails too.
    if (auto err = post_wakeup())
        throw_wakeup_failure(err);
}

inline bool
win_scheduler::stopped() const noexcept
{
    return stopped_.load(std::memory_order_acquire) != 0;
}

inline void
win_scheduler::restart()
{
    stopped_.store(0, std::memory_order_release);
    stop_event_posted_.store(0, std::memory_order_release);
    stop_failure_.store(0, std::memory_order_release);
}

inline std::size_t
win_scheduler::run()
{
    report_stop_failure();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    iocp::thread_context_guard ctx(this);

    std::size_t n = 0;
    for (;;)
    {
        if (!do_one(INFINITE, ctx.frame_))
            break;
        if (n != (std::numeric_limits<std::size_t>::max)())
            ++n;
        if (outstanding_work_.load(std::memory_order_acquire) == 0)
        {
            stop();
            break;
        }
    }
    report_stop_failure();
    return n;
}

inline std::size_t
win_scheduler::run_one()
{
    report_stop_failure();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    iocp::thread_context_guard ctx(this);
    auto n = do_one(INFINITE, ctx.frame_);
    report_stop_failure();
    return n;
}

inline std::size_t
win_scheduler::wait_one(long usec)
{
    report_stop_failure();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    iocp::thread_context_guard ctx(this);
    unsigned long timeout_ms = INFINITE;
    if (usec >= 0)
    {
        auto ms    = (static_cast<long long>(usec) + 999) / 1000;
        timeout_ms = ms >= 0xFFFFFFFELL ? static_cast<unsigned long>(0xFFFFFFFE)
                                        : static_cast<unsigned long>(ms);
    }
    auto n = do_one(timeout_ms, ctx.frame_);
    report_stop_failure();
    return n;
}

inline std::size_t
win_scheduler::poll()
{
    report_stop_failure();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    iocp::thread_context_guard ctx(this);

    std::size_t n = 0;
    while (do_one(0, ctx.frame_))
        if (n != (std::numeric_limits<std::size_t>::max)())
            ++n;
    report_stop_failure();
    return n;
}

inline std::size_t
win_scheduler::poll_one()
{
    report_stop_failure();
    if (outstanding_work_.load(std::memory_order_acquire) == 0)
    {
        stop();
        return 0;
    }

    iocp::thread_context_guard ctx(this);
    auto n = do_one(0, ctx.frame_);
    report_stop_failure();
    return n;
}

inline void
win_scheduler::post_deferred_completions(op_queue& ops)
{
    while (auto h = ops.pop())
    {
        if (::PostQueuedCompletionStatus(
                iocp_, 0, key_posted, reinterpret_cast<LPOVERLAPPED>(h)))
            continue;

        // Out of resources, put the failed op and remaining ops back
        ops.push(h);
        std::lock_guard<win_mutex> lock(dispatch_mutex_);
        completed_ops_.splice(ops);
        dispatch_required_.store(1, std::memory_order_release);
        return;
    }
}

inline std::size_t
win_scheduler::do_one(unsigned long timeout_ms, iocp::scheduler_context& frame)
{
    // Each dispatched handler starts with a full budget, which bounds
    // how long one chain of inline completions holds this thread.
    frame.inline_budget = inline_budget_max_;
    frame.inline_bytes  = inline_bytes_max_;

    bool took_wake = false;
    std::size_t n  = do_one_wait(timeout_ms, took_wake);
    // Without the timer thread, the wake is all that tells a thread
    // blocked with no timeout about a new earliest timer; leaving
    // with it would strand those threads.
    if (took_wake && !timers_)
    {
        auto* tsvc = timers();
        if (tsvc &&
            tsvc->nearest_expiry() != (timer_service::time_point::max)())
            ::PostQueuedCompletionStatus(iocp_, 0, key_wake_dispatch, nullptr);
    }
    return n;
}

inline std::size_t
win_scheduler::do_one_wait(unsigned long timeout_ms, bool& took_wake)
{
    // A handler that throws has still consumed its work.
    struct finish_on_exit
    {
        win_scheduler* self;
        ~finish_on_exit()
        {
            self->work_finished();
        }
    };

    for (;;)
    {
        // Check if we need to process timers or deferred ops.
        // Relaxed load first avoids a LOCK CMPXCHG on every iteration
        // when no timer or deferred op is pending.
        if (dispatch_required_.load(std::memory_order_relaxed) != 0 &&
            dispatch_required_.exchange(0, std::memory_order_acquire) != 0)
        {
            op_queue local_ops;
            {
                std::lock_guard<win_mutex> lock(dispatch_mutex_);
                local_ops.splice(completed_ops_);
            }
            post_deferred_completions(local_ops);

            if (auto* tsvc = timers())
                tsvc->process_expired();

            update_timeout();
        }

        unsigned long wait_ms = timeout_ms;
        if (auto* tsvc = timers(); tsvc && !timers_)
        {
            tsvc->process_expired();
            wait_ms = timer_timeout_ms(*tsvc, timeout_ms);
        }

        if (scheduler_locking_disabled_ && !fast_ops_.empty())
        {
            if (stopped())
                return 0;
            if (++fast_streak_ <= 64)
            {
                auto item = fast_ops_.pop();
                finish_on_exit on_exit{this};
                item.resume();
                return 1;
            }
            fast_streak_ = 0;
            wait_ms      = 0;
        }

        DWORD bytes             = 0;
        ULONG_PTR key           = 0;
        LPOVERLAPPED overlapped = nullptr;
        ::SetLastError(0);

        BOOL result = ::GetQueuedCompletionStatus(
            iocp_, &bytes, &key, &overlapped, wait_ms);
        DWORD dwError = ::GetLastError();

        // Handle based on completion key
        if (overlapped)
        {
            DWORD err = result ? 0 : dwError;

            switch (key)
            {
            case key_io:
            case key_result_stored:
            {
                auto* ov_op = overlapped_to_op(overlapped);

                // key_io carries fresh kernel results — publish them before
                // the CAS so that losing the race (old value 0) still leaves
                // valid data for the on_pending() re-post. For key_result_stored
                // the payload was already written and released (by the completer
                // in on_pending, or by on_completion), so we must not overwrite
                // it.
                if (key == key_io)
                    ov_op->store_result(bytes, err);

                // If old value was 1 the initiator already returned — dispatch.
                // The acquire pairs with the publisher's release so the payload
                // reads in complete() are ordered after the store that produced
                // them. If old value was 0 the initiator hasn't returned yet;
                // skip and let on_pending() re-post.
                long expected = 0;
                if (!ov_op->ready_.compare_exchange_strong(
                        expected, 1, std::memory_order_acq_rel,
                        std::memory_order_acquire))
                {
                    pending_io_.fetch_sub(1, std::memory_order_acq_rel);
                    finish_on_exit on_exit{this};
                    ov_op->complete(
                        this, ov_op->bytes_transferred, ov_op->dwError);
                    return 1;
                }
                continue;
            }

            case key_posted:
            {
                // Posted scheduler_op*: overlapped is actually a scheduler_op*
                auto* op = reinterpret_cast<scheduler_op*>(overlapped);
                finish_on_exit on_exit{this};
                op->complete(this, bytes, err);
                return 1;
            }

            case key_continuation:
            {
                // Posted work_item: overlapped is the work_node* address
                capy::work_item w{reinterpret_cast<capy::work_node*>(overlapped)};
                finish_on_exit on_exit{this};
                w.resume();
                return 1;
            }

            case key_poll:
            {
                pending_io_.fetch_sub(1, std::memory_order_acq_rel);
                finish_on_exit on_exit{this};
                // One that answers no wait is not a handler to the
                // caller, who may have asked for one.
                if (on_poll_request(overlapped, err))
                    return 1;
                continue;
            }

            default:      // LCOV_EXCL_LINE unreachable: closed key set
                continue; // LCOV_EXCL_LINE unreachable: closed key set
            }
        }

        // Signal completions (no OVERLAPPED)
        if (result)
        {
            switch (key)
            {
            case key_wake_dispatch:
                // Timer wakeup - loop to check dispatch_required_
                took_wake = true;
                continue;

            case key_shutdown:
                stop_event_posted_.store(0, std::memory_order_release);
                if (stopped())
                {
                    // Re-post for other waiting threads
                    if (auto err = post_wakeup())
                        stop_failure_.store(
                            static_cast<long>(err), std::memory_order_release);
                    return 0;
                }
                continue;

            // A key outside the closed set reaches here only if a
            // third party posts to the port.
            default:      // LCOV_EXCL_LINE unreachable: closed key set
                continue; // LCOV_EXCL_LINE unreachable: closed key set
            }
        }

        // Timeout or error. Unless a timer cut the wait short, a
        // WAIT_TIMEOUT is a finite caller timeout (wait_one/poll)
        // elapsing with no work. run()/run_one() pass INFINITE and
        // block until a real wake-up; they exit only once a
        // key_shutdown is posted.
        if (dwError != WAIT_TIMEOUT)
            detail::throw_system_error(make_err(dwError));
        if (scheduler_locking_disabled_ && !fast_ops_.empty())
            continue;
        if (wait_ms == timeout_ms)
            return 0;
        if (timeout_ms != INFINITE)
            timeout_ms -= wait_ms;
    }
}

inline void
win_scheduler::on_timer_changed(void* ctx)
{
    static_cast<win_scheduler*>(ctx)->update_timeout();
}

// Rounds up, so a timer is never seen early and polled for again.
inline unsigned long
win_scheduler::timer_timeout_ms(
    timer_service& svc, unsigned long timeout_ms) noexcept
{
    auto nearest = svc.nearest_expiry();
    if (nearest == (timer_service::time_point::max)())
        return timeout_ms;
    auto now = std::chrono::steady_clock::now();
    if (nearest <= now)
        return 0;
    auto ms =
        std::chrono::ceil<std::chrono::milliseconds>(nearest - now).count();
    // Kept below INFINITE, which would never time out.
    ms = (std::min)(ms, static_cast<decltype(ms)>(INFINITE - 1));
    return (std::min)(timeout_ms, static_cast<unsigned long>(ms));
}

inline void
win_scheduler::on_timer_service_attached(timer_service& svc)
{
    // Without the timer thread the completion-port wait timeout drives
    // timers instead. The first timer is often made inside a delay's
    // await_suspend, where a throw could only terminate.
    auto timers = make_win_timers(iocp_, &dispatch_required_);
    if (timers->start())
        timers_ = std::move(timers);
    svc.set_on_earliest_changed(
        timer_service::callback{this, &on_timer_changed});
}

inline void
win_scheduler::update_timeout()
{
    auto* tsvc = timers();
    if (!tsvc)
        return;
    if (timers_)
    {
        // Read and arm under one lock. Two threads arming at once could
        // otherwise set the timer in the opposite order of their reads
        // and leave the later expiry armed.
        std::lock_guard<win_mutex> lock(dispatch_mutex_);
        timers_->update_timeout(tsvc->nearest_expiry());
    }
    else
    {
        // A run loop may be waiting past the new earliest expiry.
        ::PostQueuedCompletionStatus(iocp_, 0, key_wake_dispatch, nullptr);
    }
}

} // namespace boost::corosio::detail

// Defer including the poller until the scheduler is fully defined,
// since the poller's inline methods call back into win_scheduler. This
// also gives the ctor, dtor and afd_poller() below a complete
// win_afd_poller type: the constructor builds it, the destructor and
// unique_ptr's deleter tear it down.
//
// The macro lets win_afd_poller.hpp diagnose direct inclusion
// (which would land it here with win_scheduler still incomplete).
#define BOOST_COROSIO_DETAIL_IOCP_WIN_SCHEDULER_BODY_DONE
#include <boost/corosio/native/detail/iocp/win_afd_poller.hpp>

namespace boost::corosio::detail {

inline win_scheduler::win_scheduler(
    capy::execution_context&, int concurrency_hint)
    : iocp_(nullptr)
{
    // concurrency_hint < 0 means use system default (DWORD(~0) = max)
    iocp_ = ::CreateIoCompletionPort(
        INVALID_HANDLE_VALUE, nullptr, 0,
        static_cast<DWORD>(
            concurrency_hint >= 0 ? concurrency_hint : DWORD(~0)));

    if (iocp_ == nullptr)
        detail::throw_system_error(make_err(::GetLastError()));

    apply_sweep_env();
    try
    {
        afd_poller_ = std::make_unique<win_afd_poller>(*this);
    }
    catch (...)
    {
        // ~win_scheduler never runs for a constructor that throws, and
        // the port is a raw handle nothing else owns.
        ::CloseHandle(iocp_);
        iocp_ = nullptr;
        throw;
    }
}

inline void
win_scheduler::shutdown()
{
    if (timers_)
        timers_->stop();

    wait_cancels_posting();

    // Reap every packet still owed to the port before the services
    // free the op memory those packets reference. Work-guard credits,
    // posted handlers, and queued continuations have no bearing here.
    while (pending_io_.load(std::memory_order_acquire) > 0)
    {
        fast_ops_.clear();
        op_queue ops;
        {
            std::lock_guard<win_mutex> lock(dispatch_mutex_);
            ops.splice(completed_ops_);
        }

        // Deferred-queue entries are process-owned (failed-post
        // fallbacks and posted handlers); no packet references them.
        while (auto* h = ops.pop())
            h->destroy();

        DWORD bytes;
        ULONG_PTR key;
        LPOVERLAPPED overlapped;
        ::GetQueuedCompletionStatus(
            iocp_, &bytes, &key, &overlapped, iocp::shutdown_drain_timeout_ms);
        if (overlapped)
        {
            if (key == key_posted)
            {
                auto* op = reinterpret_cast<scheduler_op*>(overlapped);
                op->destroy();
            }
            else if (key == key_continuation)
            {
                // Drain without resuming: destroy/unwind the parked work item.
                capy::work_item{reinterpret_cast<capy::work_node*>(overlapped)}.reset();
            }
            else if (key == key_poll)
            {
                pending_io_.fetch_sub(1, std::memory_order_acq_rel);
                win_afd_poller::abandon(overlapped);
            }
            else
            {
                pending_io_.fetch_sub(1, std::memory_order_acq_rel);
                auto* op = overlapped_to_op(overlapped);
                op->destroy();
            }
        }
    }

    // Final sweep: packets can sit in the port or deferred queue
    // without a pending_io_ count (posted directly against the
    // handle). Destroy them so service teardown does not free state
    // they still reference.
    sweep_port();
}

inline void
win_scheduler::sweep_port() noexcept
{
    for (;;)
    {
        fast_ops_.clear();
        op_queue ops;
        {
            std::lock_guard<win_mutex> lock(dispatch_mutex_);
            ops.splice(completed_ops_);
        }
        while (auto* h = ops.pop())
            h->destroy();

        DWORD bytes;
        ULONG_PTR key;
        LPOVERLAPPED overlapped;
        BOOL const dequeued =
            ::GetQueuedCompletionStatus(iocp_, &bytes, &key, &overlapped, 0);
        if (!overlapped)
        {
            // A signal such as stop()'s carries no operation, and
            // packets posted after it still need sweeping; only an
            // empty port ends the sweep.
            if (!dequeued)
                break;
            continue;
        }
        if (key == key_posted)
        {
            reinterpret_cast<scheduler_op*>(overlapped)->destroy();
        }
        else if (key == key_continuation)
        {
            capy::work_item{reinterpret_cast<capy::work_node*>(overlapped)}.reset();
        }
        else if (key == key_poll)
        {
            win_afd_poller::abandon(overlapped);
        }
        else
        {
            overlapped_to_op(overlapped)->destroy();
        }
    }
}

inline win_scheduler::~win_scheduler()
{
    // A timer made after shutdown starts a thread that posts to the
    // port, so it is joined before the port closes.
    timers_.reset();
    afd_poller_.reset();

    if (iocp_ != nullptr)
    {
        // Services give up their work in shutdown(), but anything posted
        // after the drain, such as from a destructor, is still destroyed.
        sweep_port();
        ::CloseHandle(iocp_);
    }
}

inline win_afd_poller&
win_scheduler::afd_poller()
{
    return *afd_poller_;
}

inline bool
win_scheduler::on_poll_request(LPOVERLAPPED ov, unsigned long err)
{
    return afd_poller_->on_request(ov, err);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_SCHEDULER_HPP
