//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_TIMER_HPP
#define BOOST_COROSIO_DETAIL_TIMER_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/await_context.hpp>

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <limits>
#include <new>
#include <stop_token>
#include <system_error>

namespace boost::corosio::detail {

// timer_service is defined in timer_service.hpp, which includes this
// header. waiter_node and wait_awaitable are defined below the timer
// class: waiter_node stores a timer::implementation*, which cannot be
// forward-declared as a nested type. implementation stores only a
// waiter_node pointer, so this forward declaration suffices for its
// data layout.
class timer_service;
struct waiter_node;
struct wait_awaitable;

/** An asynchronous timer for coroutine I/O.

    This class provides asynchronous timer operations that return
    awaitable types. The timer can be used to schedule operations
    to occur after a specified duration or at a specific time point.

    Each timer carries at most one wait: `delay` and `timeout` own a
    private timer per `co_await`. When the timer expires the waiter
    completes with success; a cancelled wait completes with an error
    that compares equal to `capy::cond::canceled`.

    Each timer operation participates in the affine awaitable protocol.
    It resumes the awaiting coroutine through that coroutine's executor,
    not through the executor of the context that owns the timer.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe.

    @par Semantics
    Timers are not backed by per-timer kernel objects. The io_context's
    timer service keeps a process-side min-heap of pending expirations;
    the nearest expiry drives the reactor's poll timeout, and expirations
    are processed in the run loop.
*/
class BOOST_COROSIO_DECL timer : public io_object
{
    friend struct wait_awaitable;

public:
    /** Backend state and wait entry point for a timer.

        Holds per-timer state ( expiry, heap position, the single waiter ) and
        the `wait` entry point used by the awaitable returned from
        @ref timer::wait. There is exactly one concrete timer backend,
        so `wait` is a plain member function rather than a virtual
        dispatch point.
    */
    struct implementation
        : io_object::implementation
        , intrusive_list<implementation>::node
    {
        /// Sentinel value indicating the timer is not in the heap.
        static constexpr std::size_t npos =
            (std::numeric_limits<std::size_t>::max)();

        // Only mutated by the owning thread (expires_at/expires_after)
        // before a wait is published; cross-thread consumers read the
        // heap entry's copied time_, never this field, so it needs no
        // atomicity.
        /// The absolute expiry time point.
        std::chrono::steady_clock::time_point expiry_{};

        // heap_index_ and might_have_pending_waits_ are cross-thread
        // hints, not authoritative state: the real state lives in the
        // heap and the published waiter under timer_service::mutex_. Every
        // unlocked fast-out that reads them is either re-validated under
        // the mutex or safe under a stale value in both directions, and
        // any locked writer / locked reader pair is already ordered by
        // the mutex, so heap_index_ is relaxed. A false flag is the
        // exception: a canceller that trusts it skips the lock and may
        // recycle the impl, so drains store it with release and the
        // fast-out loads it with acquire.
        /// Index in the timer service's min-heap, or `npos`.
        std::atomic<std::size_t> heap_index_{npos};

        // false implies waiter_ is null: both are cleared together
        // under the service mutex.
        /// True if `wait()` has been called since last cancel.
        std::atomic<bool> might_have_pending_waits_{false};

        /// The timer service that owns this implementation.
        timer_service* svc_ = nullptr;

        // Exactly one wait may be outstanding: delay and timeout own
        // a private timer per co_await, and the service's drains rely
        // on the one-to-one pairing.
        /// The waiter published on this timer, or `nullptr`.
        waiter_node* waiter_ = nullptr;

        /// Construct bound to the given timer service.
        explicit implementation(timer_service& svc) noexcept : svc_(&svc) {}

        /** Reset recycled state to fresh-impl values.

            Both recycling tiers in `timer_service::construct()` — the
            thread-local single-slot cache and the service's
            `object_pool` fallback — call this, so the reset exists in
            one place rather than duplicated per tier.
        */
        void reuse() noexcept
        {
            expiry_ = {};
            heap_index_.store(npos, std::memory_order_relaxed);
            might_have_pending_waits_.store(
                false, std::memory_order_relaxed);
            BOOST_COROSIO_ASSERT(waiter_ == nullptr);
        }

        /// Recycle into the owning service's pool at zero references.
        void retire() noexcept override
        {
            recycle();
        }

        /** Return this implementation to the owning service's pool.

            Defined in timer.cpp: calling `svc_->pool_` needs
            `timer_service`'s complete type, which this header only
            forward-declares. `retire` stays inline so the class has no
            key function: every translation unit then emits its own
            vtable, which a DLL never exports on its own.
        */
        BOOST_COROSIO_DECL void recycle() noexcept;

        /** Check whether the timer is expired and absent from the heap.

            The single definition of the already-expired fast-path
            predicate: `await_suspend` tests it inline and `wait()`
            re-tests it because the expiry can elapse between the two
            reads.
        */
        bool already_expired() const noexcept
        {
            return heap_index_.load(std::memory_order_relaxed) == npos &&
                (expiry_ == (std::chrono::steady_clock::time_point::min)() ||
                 expiry_ <= std::chrono::steady_clock::now());
        }

        /** Asynchronously wait for the timer to expire.

            Publishes the waiter into the service's heap and the
            timer's waiter slot, after which it may complete on any
            thread. If the timer is already expired and not in the
            heap, completes by posting the continuation without
            publishing.

            @pre @p w is fully initialized, and its storage (the awaitable
                on the suspended coroutine's frame) outlives the wait.

            @param w The waiter to publish.
        */
        // Exported at member level: dllexport on the enclosing timer
        // class does not extend to nested classes, and header-inline
        // callers (wait_awaitable::await_suspend) reference this
        // symbol from outside the corosio DLL.
        BOOST_COROSIO_DECL
        std::coroutine_handle<> wait(waiter_node& w);

        /** Publish a waiter unconditionally.

            Like `wait`, but never takes the elapsed fast path. The
            fast path posts the continuation directly, bypassing the
            embedded op; hook-driven waits must observe every
            completion through the op, where the re-arm hook runs.

            @pre Same as `wait`.

            @param w The waiter to publish.
        */
        std::coroutine_handle<> publish(waiter_node& w);
    };

    /// The clock type used for time operations.
    using clock_type = std::chrono::steady_clock;

    /// The time point type for absolute expiry times.
    using time_point = clock_type::time_point;

    /// The duration type for relative expiry times.
    using duration = clock_type::duration;

    /** Destructor.

        Cancels any pending operations and releases timer resources.
    */
    ~timer() override;

    /** Construct a timer from an execution context.

        @param ctx The execution context that will own this timer. It
            must be a corosio io_context; otherwise the constructor
            throws (a timer service is required).

        @throws std::logic_error if @p ctx is not an io_context.
    */
    explicit timer(capy::execution_context& ctx);

    /** Move constructor.

        Transfers ownership of the timer resources. Required so a
        disengaged `std::optional<timer>` is movable; a timer is never
        moved while a wait is published.

        @pre No awaitables returned by @p other's methods exist.
    */
    timer(timer&&) noexcept = default;

    /** Move assignment operator.

        Closes any existing timer and transfers ownership.

        @pre No awaitables returned by either `*this` or @p other's
            methods exist.
    */
    timer& operator=(timer&&) noexcept = default;

    timer(timer const&)            = delete;
    timer& operator=(timer const&) = delete;

    /** Return the timer's expiry time as an absolute time.

        @return The expiry time point. If no expiry has been set,
            returns a default-constructed time_point.
    */
    time_point expiry() const noexcept
    {
        return get().expiry_;
    }

    /** Set the timer's expiry time as an absolute time.

        @pre No wait is published on this timer.

        @param t The expiry time to be used for the timer.
    */
    void expires_at(time_point t)
    {
        auto& impl = get();
        BOOST_COROSIO_ASSERT(
            impl.heap_index_.load(std::memory_order_relaxed) ==
            implementation::npos);
        impl.expiry_ = t;
    }

    /** Set the timer's expiry time relative to now.

        @pre No wait is published on this timer.

        @param d The expiry time relative to now.
    */
    void expires_after(duration d)
    {
        auto& impl = get();
        BOOST_COROSIO_ASSERT(
            impl.heap_index_.load(std::memory_order_relaxed) ==
            implementation::npos);
        if (d <= duration::zero())
            impl.expiry_ = (time_point::min)();
        else
        {
            // Saturate rather than overflow: a clamped near-max duration
            // (e.g. delay(hours::max())) would wrap now() + d past the
            // clock's range and appear already elapsed.
            auto const now = clock_type::now();
            impl.expiry_ =
                ((time_point::max)() - now < d) ? (time_point::max)() : now + d;
        }
    }

    /** Set the timer's expiry time relative to now.

        This is a convenience overload that accepts any duration type
        and converts it to the timer's native duration type.

        @param d The expiry time relative to now.
    */
    template<class Rep, class Period>
    void expires_after(std::chrono::duration<Rep, Period> d)
    {
        expires_after(std::chrono::duration_cast<duration>(d));
    }

    /** Wait for the timer to expire.

        At most one wait may be outstanding at a time.

        The operation supports cancellation via `std::stop_token` through
        the affine awaitable protocol. If the associated stop token is
        triggered, only that waiter completes with an error that
        compares equal to `capy::cond::canceled`.

        This timer must outlive the returned awaitable.

        @return An awaitable that completes with `results<>`.
    */
    // Defined below wait_awaitable, which needs timer complete.
    inline wait_awaitable wait();

    /** Publish a hook-driven wait.

        Bypasses the elapsed fast path so every completion is
        delivered through the waiter's embedded op, where the
        re-arm hook is consulted. Used by awaitables that
        re-publish the waiter to continue a logical wait across
        several timer expirations.

        @pre @p w is fully initialized ( handle, executor, stop token,
            hook fields ) and its storage outlives the wait.

        @param w The waiter to publish.

        @return `std::noop_coroutine()`.
    */
    std::coroutine_handle<> publish_wait(waiter_node& w);

    /** Re-arm an already-fired waiter with a new relative expiry.

        Stores the ( saturated ) expiry and re-publishes @p w. The
        waiter's original work count and stop callback remain in
        effect. Must only be called from the waiter's re-arm hook,
        where the waiter has been popped from the service but not
        yet resumed.

        @pre The timer has no other waiters — this is what makes the
            unlocked expiry write race-free.

        Re-publication needs heap capacity and can fail under
        allocation pressure. On failure the waiter is left exactly as
        the hook received it, so the caller completes the wait through
        the normal resume path instead of re-arming.

        @param w The waiter to re-publish.
        @param d The next expiry relative to now.

        @return `true` if re-published; `false` if allocation failed.
    */
    [[nodiscard]] bool rearm_wait(waiter_node& w, duration d) noexcept;

protected:
    explicit timer(handle h) noexcept : io_object(std::move(h)) {}

private:
    /// Return the underlying implementation.
    implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

/** Frame-resident per-wait state for a timer wait.

    One node exists per `co_await` on a timer, embedded in the
    awaitable on the suspended coroutine's frame — never allocated.
    Once published by `implementation::wait()` the node may be
    completed from any thread; every completion path finishes
    touching the node before resuming or abandoning the coroutine,
    because either act may end the node's storage.

    The node owns no resources: the stop token is borrowed from the
    awaiting chain's `await_context` (which outlives the suspension) and
    the stop callback is managed manually in `cb_buf_`, destroyed on
    every completion path before the frame can die.
*/
struct BOOST_COROSIO_SYMBOL_VISIBLE waiter_node
    : intrusive_list<waiter_node>::node
{
    // Embedded completion op — avoids heap allocation per fire/cancel.
    // The inline waiter_node constructor references do_complete and the
    // vtable from translation units that reach this header through
    // delay.hpp without ever including timer_service.hpp, so the work
    // is exported from timer.cpp. The overrides stay inline so the class
    // has no key function: every TU then emits its own vtable, which a
    // DLL never exports on its own.
    struct BOOST_COROSIO_SYMBOL_VISIBLE completion_op final : scheduler_op
    {
        waiter_node* waiter_ = nullptr;

        BOOST_COROSIO_DECL
        static void do_complete(
            void* owner, scheduler_op* base, std::uint32_t, std::uint32_t);

        completion_op() noexcept : scheduler_op(&do_complete) {}

        void operator()() noexcept override
        {
            complete();
        }

        void destroy() override
        {
            discard();
        }

        /// Resume the waiting coroutine, or let its re-arm hook keep it parked.
        BOOST_COROSIO_DECL void complete() noexcept;

        /// Release the wait without resuming, during scheduler shutdown.
        BOOST_COROSIO_DECL void discard();
    };

    // Per-waiter stop_token cancellation
    struct canceller
    {
        waiter_node* waiter_;
        BOOST_COROSIO_DECL void operator()() const;
    };

    using stop_cb_type = std::stop_callback<canceller>;

    // nullptr once unpublished from the timer ( concurrency marker )
    /// The timer this waiter is published on, or `nullptr`.
    timer::implementation* impl_ = nullptr;

    /// The timer service that completes this waiter.
    timer_service* svc_ = nullptr;

    /// The coroutine chain handle that resumes the coroutine.
    capy::coro_chain cont_;

    /// The executor the coroutine resumes on.
    capy::executor_ref d_;

    // Borrowed from the awaiting chain's await_context, which outlives the
    // suspension; the node holds no owning state.
    /// The stop token observed for cancellation.
    std::stop_token const* token_ = nullptr;

    /// The completion result read by `await_resume`.
    std::error_code ec_;

    // Consulted by the completion op before resuming; lets a
    // clock-facade wait re-publish itself instead of completing.
    // Never consulted on the shutdown destroy path. Consulted on
    // every completion, including cancellation ( `ec_` set ) — the
    // hook must inspect `w`'s `ec_` and must not re-arm a canceled
    // waiter. Runs inside the completion path; must not throw.
    /// Re-arm hook: return true to skip resumption ( wait continues ).
    bool (*on_fire_)(void*) noexcept = nullptr;

    /// Context passed to `on_fire_` ( the owning awaitable ).
    void* on_fire_ctx_ = nullptr;

    /// The embedded completion op posted to the scheduler.
    completion_op op_;

    // stop_callback is neither movable nor assignable; construct it
    // in place once the node is pinned on the coroutine frame, and
    // destroy it manually on every completion path.
    /// Storage for the armed stop callback.
    alignas(stop_cb_type) unsigned char cb_buf_[sizeof(stop_cb_type)];

    /// True while `cb_buf_` holds a live stop callback.
    bool cb_active_ = false;

    waiter_node() noexcept
    {
        op_.waiter_ = this;
    }

    // The embedded op self-points and the list hooks are published
    // to other threads; the node never moves.
    waiter_node(waiter_node const&)            = delete;
    waiter_node& operator=(waiter_node const&) = delete;

    /** Bind the coroutine and its environment before publication.

        The single definition of the fields every wait must populate
        before the node is published; hook-driven waits additionally
        set `on_fire_` / `on_fire_ctx_`.

        @param h The coroutine to resume on completion.
        @param env The awaiting chain's environment; must outlive
            the suspension.
    */
    void bind(std::coroutine_handle<> h, capy::await_context const& env) noexcept
    {
        cont_  = env.park(h);
        d_     = env.executor;
        token_ = &env.stop_token;
    }

    /** Arm the stop callback.

        @pre `token_` is set.
    */
    void arm_stop_cb()
    {
        new (cb_buf_) stop_cb_type(*token_, canceller{this});
        cb_active_ = true;
    }

    /// Destroy the stop callback if armed.
    void reset_stop_cb() noexcept
    {
        if (cb_active_)
        {
            std::launder(reinterpret_cast<stop_cb_type*>(cb_buf_))
                ->~stop_cb_type();
            cb_active_ = false;
        }
    }
};

/** Awaitable returned by `timer::wait()`.

    Carries the waiter node so a wait performs no allocation. The
    awaitable is movable only before `await_suspend` publishes the
    node (a move builds a fresh, quiescent node); afterwards it is
    pinned on the coroutine frame until the wait completes.
*/
struct wait_awaitable
{
    timer& t_;
    waiter_node w_;

    explicit wait_awaitable(timer& t) noexcept : t_(t) {}

    wait_awaitable(wait_awaitable&& o) noexcept : t_(o.t_) {}

    wait_awaitable(wait_awaitable const&)            = delete;
    wait_awaitable& operator=(wait_awaitable const&) = delete;
    wait_awaitable& operator=(wait_awaitable&&)      = delete;

    bool await_ready() const noexcept
    {
        return false;
    }

    // Cancellation surfaces through w_.ec_: the stop_token path in
    // wait() completes the waiter with error::canceled written to
    // it, so there is no separate token to consult here.
    [[nodiscard]] capy::results<> await_resume() const noexcept
    {
        return {w_.ec_};
    }

    auto await_suspend(std::coroutine_handle<> h, capy::await_context const* env)
        -> std::coroutine_handle<>
    {
        auto& impl = t_.get();
        w_.bind(h, *env);

        // Inline fast path: already expired and not in the heap.
        // Post instead of dispatch so the coroutine yields to the
        // scheduler, allowing other queued work to run.
        if (impl.already_expired())
        {
            w_.ec_ = {};
            w_.d_.post(std::move(w_.cont_));
            return std::noop_coroutine();
        }

        return impl.wait(w_);
    }
};

inline wait_awaitable
timer::wait()
{
    return wait_awaitable(*this);
}

} // namespace boost::corosio::detail

#endif
