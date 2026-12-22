//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/detail/conditionally_enabled_event.hpp>
#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/test/socket_pair.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/async_event.hpp>
#include <boost/capy/ex/frame_allocator.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>
#include <boost/capy/when_all.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <stop_token>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <tuple>
#include <utility>

#include <boost/corosio/detail/platform.hpp>
#if BOOST_COROSIO_HAS_EPOLL
#include <sys/epoll.h>
#endif
#if BOOST_COROSIO_POSIX
#include <poll.h>
#include <sys/socket.h>
#endif

#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

// Coroutine that increments a counter when resumed
struct counter_coro
{
    struct promise_type
    {
        int* counter_ = nullptr;

        counter_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void()
        {
            if (counter_)
                ++(*counter_);
        }

        void unhandled_exception()
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> h;

    operator std::coroutine_handle<>() const
    {
        return h;
    }
};

inline counter_coro
make_coro(int& counter)
{
    auto c                 = []() -> counter_coro { co_return; }();
    c.h.promise().counter_ = &counter;
    return c;
}

// Coroutine that increments an atomic counter when resumed
struct atomic_counter_coro
{
    struct promise_type
    {
        std::atomic<int>* counter_ = nullptr;

        atomic_counter_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void()
        {
            if (counter_)
                counter_->fetch_add(1, std::memory_order_relaxed);
        }

        void unhandled_exception()
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> h;

    operator std::coroutine_handle<>() const
    {
        return h;
    }
};

inline atomic_counter_coro
make_atomic_coro(std::atomic<int>& counter)
{
    auto c                 = []() -> atomic_counter_coro { co_return; }();
    c.h.promise().counter_ = &counter;
    return c;
}

// Shared state for the peer-utilization barrier (see testHintOneWakesPeers).
struct gate_state
{
    std::mutex mtx;
    std::condition_variable cv;
    int active     = 0; // gates currently in the barrier
    int peak       = 0; // max concurrent gates observed
    int release_at = 0; // release once this many overlap
};

// Coroutine that, when resumed, blocks until `release_at` gates are running
// concurrently (or a deadline elapses). Observing peak >= 2 requires two
// gates to run on distinct run threads at once, i.e. a parked peer must have
// been woken. Note we release at 2 rather than the gate count: one run thread
// is always occupied servicing the reactor poll, so full N-way overlap is not
// expected.
struct gate_coro
{
    struct promise_type
    {
        gate_state* st = nullptr;

        gate_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void()
        {
            std::unique_lock<std::mutex> lk(st->mtx);
            int cur = ++st->active;
            if (cur > st->peak)
                st->peak = cur;
            if (st->active >= st->release_at)
                st->cv.notify_all();
            else
                st->cv.wait_for(lk, std::chrono::seconds(2), [&] {
                    return st->active >= st->release_at;
                });
            --st->active;
        }

        void unhandled_exception()
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> h;

    operator std::coroutine_handle<>() const
    {
        return h;
    }
};

inline gate_coro
make_gate(gate_state& st)
{
    auto c           = []() -> gate_coro { co_return; }();
    c.h.promise().st = &st;
    return c;
}

// Coroutine whose promise destructor increments a counter.
// Both initial_suspend and final_suspend return suspend_always so the
// frame is only freed by an explicit .destroy() call.
struct destroy_counter_coro
{
    struct promise_type
    {
        int* counter_ = nullptr;

        destroy_counter_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_always final_suspend() noexcept
        {
            return {};
        }
        void return_void() {}
        void unhandled_exception()
        {
            std::terminate();
        }

        ~promise_type()
        {
            if (counter_)
                ++(*counter_);
        }
    };

    std::coroutine_handle<promise_type> h;

    operator std::coroutine_handle<>() const
    {
        return h;
    }
};

inline destroy_counter_coro
make_destroy_coro(int& counter)
{
    auto c                 = []() -> destroy_counter_coro { co_return; }();
    c.h.promise().counter_ = &counter;
    return c;
}

// Coroutine that checks running_in_this_thread when resumed
struct check_coro
{
    struct promise_type
    {
        bool* result_                  = nullptr;
        io_context::executor_type* ex_ = nullptr;

        check_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void()
        {
            if (result_ && ex_)
                *result_ = ex_->running_in_this_thread();
        }

        void unhandled_exception()
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> h;

    operator std::coroutine_handle<>() const
    {
        return h;
    }
};

inline check_coro
make_check_coro(bool& result, io_context::executor_type& ex)
{
    auto c                = []() -> check_coro { co_return; }();
    c.h.promise().result_ = &result;
    c.h.promise().ex_     = &ex;
    return c;
}

// Helper: post a bare coroutine handle (heap-allocating path).
// Test-only: uses the heap-allocating overload since the handle has
// no enclosing capy::continuation.
inline void
post_coro(io_context::executor_type& ex, std::coroutine_handle<> h)
{
    ex.post(h);
}

// Runs a function when resumed. An exception from the function leaves
// the frame suspended at its end, for the caller to destroy.
struct fn_coro
{
    struct promise_type
    {
        fn_coro get_return_object()
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }
        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void() {}

        void unhandled_exception()
        {
            throw;
        }
    };

    std::coroutine_handle<promise_type> h;
};

inline fn_coro
make_fn_coro(std::function<void()> f)
{
    f();
    co_return;
}

// Post a function, returning the frame that runs it.
inline std::coroutine_handle<>
post_fn(io_context::executor_type ex, std::function<void()> f)
{
    auto h = make_fn_coro(std::move(f)).h;
    ex.post(h);
    return h;
}

// Reschedules the awaiting coroutine through the executor.
struct repost_awaitable
{
    io_context::executor_type ex;

    bool await_ready() const noexcept
    {
        return false;
    }

    void await_suspend(std::coroutine_handle<> h) const
    {
        ex.post(h);
    }

    void await_resume() const noexcept {}
};

// Runs to completion without an owner; between iterations its handle
// lives in a parking_lot. Starts suspended so its ramp returns before the
// frame moves to another thread: GCC's ramp updates a non-atomic frame
// refcount after the body first suspends.
struct parked_coro
{
    struct promise_type
    {
        parked_coro get_return_object() noexcept
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_always initial_suspend() noexcept
        {
            return {};
        }

        std::suspend_never final_suspend() noexcept
        {
            return {};
        }

        void return_void() {}

        void unhandled_exception()
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> h;
};

struct parking_lot
{
    std::atomic<void*> addr{nullptr};

    BOOST_CAPY_NOINLINE void park(std::coroutine_handle<> h)
    {
        addr.store(h.address(), std::memory_order_release);
    }

    std::coroutine_handle<> take() noexcept
    {
        void* p;
        while (!(p = addr.exchange(nullptr, std::memory_order_acquire)))
            std::this_thread::yield();
        return std::coroutine_handle<>::from_address(p);
    }
};

struct park_awaitable
{
    parking_lot* lot;

    bool await_ready() const noexcept
    {
        return false;
    }

    void await_suspend(std::coroutine_handle<> h)
    {
        lot->park(h);
    }

    void await_resume() const noexcept {}
};

BOOST_CAPY_NOINLINE bool
outlined_running_in_this_thread(io_context::executor_type const& ex) noexcept
{
    return ex.running_in_this_thread();
}

// A TLS read at the head of a loop lets the optimizer hoist its address
// above the first suspension (llvm/llvm-project#81937).
inline parked_coro
check_running_loop(
    io_context::executor_type ex,
    parking_lot* lot,
    bool* inlined,
    bool* outlined,
    int n)
{
    for (int i = 0;;)
    {
        inlined[i]  = ex.running_in_this_thread();
        outlined[i] = outlined_running_in_this_thread(ex);
        if (++i == n)
            break;
        co_await park_awaitable{lot};
    }
}

// Parks until it runs on ex's thread. The TLS read is the loop's exit
// test, the shape loop rotation hoisted (llvm/llvm-project#81937).
inline parked_coro
wait_for_context(
    io_context::executor_type ex,
    parking_lot* lot,
    int n,
    int* rounds,
    std::atomic<bool>* finished)
{
    while (!ex.running_in_this_thread())
    {
        if (++*rounds == n)
            break;
        co_await park_awaitable{lot};
    }
    finished->store(true);
}

// Keeps the ready queue non-empty until `done` is set.
inline counter_coro
spin_until(io_context::executor_type ex, bool const& done)
{
    while (!done)
        co_await repost_awaitable{ex};
}

inline capy::task<capy::results<>>
set_event_task(capy::async_event& evt)
{
    evt.set();
    co_return capy::results<>{std::error_code{}};
}

// Completes without suspending.
inline capy::task<capy::results<>>
ready_task()
{
    co_return capy::results<>{std::error_code{}};
}

inline capy::task<void>
when_all_set_event_main(bool& finished)
{
    capy::async_event evt;
    [[maybe_unused]] auto [ec, a, b] =
        co_await capy::when_all(evt.wait(), set_event_task(evt));
    BOOST_TEST(!ec);
    finished = true;
}

template<auto Backend>
struct io_context_test
{
    void testConstruction()
    {
        // Default construction
        {
            io_context ioc;
            BOOST_TEST(!ioc.stopped());
        }

        // Construction with concurrency hint
        {
            io_context ioc(1);
            BOOST_TEST(!ioc.stopped());
        }
    }

    void testConstructionWithOptions()
    {
        // Tune reactor budgets so the option-applying constructor path
        // exercises non-default values.
        io_context_options opts;
        opts.max_events_per_poll   = 256;
        opts.inline_budget_initial = 4;
        opts.inline_budget_max     = 32;
        opts.unassisted_budget     = 8;

        io_context ioc(opts, 2);
        BOOST_TEST(!ioc.stopped());

        // Single-arg constructor with options + default concurrency
        io_context ioc2(opts);
        BOOST_TEST(!ioc2.stopped());
    }

    // Every backend takes every choice; only IOCP acts on it.
    void testConstructionWithSkipOnSuccess()
    {
        BOOST_TEST(
            io_context_options{}.skip_on_success ==
            skip_on_success_mode::automatic);

        for (auto m :
             {skip_on_success_mode::automatic, skip_on_success_mode::enabled,
              skip_on_success_mode::disabled})
        {
            io_context_options opts;
            opts.skip_on_success = m;
            io_context ioc(Backend, opts, 1);
            BOOST_TEST(!ioc.stopped());
        }
    }

    // The budget is range-checked whatever the backend.
    void testInlineBudgetOutOfRange()
    {
        io_context_options budget;
        budget.inline_budget_max =
            static_cast<unsigned>((std::numeric_limits<int>::max)()) + 1u;
        BOOST_TEST_THROWS(io_context(Backend, budget), std::invalid_argument);
    }

    void testConstructionWithThreadPoolSize()
    {
        io_context_options opts;
        opts.thread_pool_size = 4;
        io_context ioc(Backend, opts, 2);
        BOOST_TEST(!ioc.stopped());
    }

    void testConstructionSingleThreaded()
    {
        // Lockless mode is enabled solely by opts.locking; the concurrency
        // hint is unrelated to the safety contract.
        io_context_options opts;
        opts.locking = locking_mode::unsafe;
        io_context ioc(Backend, opts, 1);
        BOOST_TEST(!ioc.stopped());

        int counter = 0;
        auto ex     = ioc.get_executor();
        post_coro(ex, make_coro(counter));
        std::size_t n = ioc.run();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    // A lockless tier normalizes the effective concurrency hint to 1 for
    // downstream tuning (reactor budget heuristic, IOCP concurrency),
    // regardless of the hint the caller passed; the safe tier passes it
    // through unchanged. (Independent of Backend; runs per backend harmlessly.)
    void testEffectiveConcurrencyHint()
    {
        io_context_options opts;

        opts.locking = locking_mode::safe;
        BOOST_TEST(detail::effective_concurrency_hint(opts, 8) == 8u);
        BOOST_TEST(detail::effective_concurrency_hint(opts, 1) == 1u);

        opts.locking = locking_mode::unsafe_io;
        BOOST_TEST(detail::effective_concurrency_hint(opts, 8) == 1u);

        opts.locking = locking_mode::unsafe;
        BOOST_TEST(detail::effective_concurrency_hint(opts, 8) == 1u);
    }

    void testConstructionUnsafeIo()
    {
        // The unsafe_io tier elides only per-descriptor I/O locks; the
        // scheduler still runs work normally on its single thread.
        io_context_options opts;
        opts.locking = locking_mode::unsafe_io;
        io_context ioc(Backend, opts, 1);
        BOOST_TEST(!ioc.stopped());

        int counter = 0;
        auto ex     = ioc.get_executor();
        post_coro(ex, make_coro(counter));
        std::size_t n = ioc.run();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    // A lockless context destroyed on another thread than the one that
    // made and ran it still abandons the coroutines suspended in it.
    void testUnsafeIoDestroyedOnAnotherThread()
    {
        struct counted
        {
            int* down_;

            ~counted()
            {
                if (down_)
                    ++*down_;
            }

            explicit counted(int* d) noexcept : down_(d) {}

            counted(counted&& o) noexcept
                : down_(std::exchange(o.down_, nullptr))
            {
            }
        };

        int down = 0;
        io_context_options opts;
        opts.locking = locking_mode::unsafe_io;
        auto ioc     = std::make_unique<io_context>(Backend, opts, 1);
        {
            auto [a, b] = test::must(test::make_socket_pair(*ioc));
            capy::run_async(ioc->get_executor())(
                [](tcp_socket s, tcp_socket, counted) -> capy::task<> {
                    char c;
                    std::ignore =
                        co_await s.read_some(capy::mutable_buffer(&c, 1));
                }(std::move(a), std::move(b), counted(&down)));
        }
        std::ignore = ioc->poll(); // the read parks
        std::thread([&] { ioc.reset(); }).join();
        BOOST_TEST_EQ(down, 1);
    }

    void testGetExecutor()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Executor should be valid
        io_context::executor_type ex2 = ioc.get_executor();
        BOOST_TEST(ex == ex2);
    }

    void testRun()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // Post some work
        post_coro(ex, make_coro(counter));
        post_coro(ex, make_coro(counter));
        post_coro(ex, make_coro(counter));

        // Run should execute all work
        std::size_t n = ioc.run();
        BOOST_TEST(n == 3);
        BOOST_TEST(counter == 3);
    }

    void testRunOne()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        post_coro(ex, make_coro(counter));
        post_coro(ex, make_coro(counter));

        // run_one should execute exactly one
        std::size_t n = ioc.run_one();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);

        // run_one again
        n = ioc.run_one();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 2);

        // No more work - would block, so use poll_one instead
    }

    void testPoll()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // Poll with no work should return 0 and stop the context
        std::size_t n = ioc.poll();
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());

        // Add work
        post_coro(ex, make_coro(counter));
        post_coro(ex, make_coro(counter));

        // Must restart after stop before poll will process handlers
        ioc.restart();

        // Poll should execute all ready work
        n = ioc.poll();
        BOOST_TEST(n == 2);
        BOOST_TEST(counter == 2);
    }

    void testPollOne()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // poll_one with no work should return 0 and stop the context
        std::size_t n = ioc.poll_one();
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());

        post_coro(ex, make_coro(counter));
        post_coro(ex, make_coro(counter));

        // Must restart after stop before poll_one will process handlers
        ioc.restart();

        // poll_one should execute exactly one
        n = ioc.poll_one();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);

        n = ioc.poll_one();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 2);

        // No more work - stops again
        n = ioc.poll_one();
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());
    }

    // A run nested in a handler must see work that handler posted,
    // rather than leave it until the handler returns.
    void nestedRunSeesPostedWork(int mode)
    {
        io_context ioc(Backend);
        auto ex         = ioc.get_executor();
        int counter     = 0;
        int seen        = -1;
        std::size_t ran = 0;
        auto outer      = [&]() -> capy::task<> {
            post_coro(ex, make_coro(counter));
            ran  = mode == 0 ? ioc.poll()
                 : mode == 1 ? ioc.poll_one()
                             : ioc.run_one();
            seen = counter;
            co_return;
        };
        capy::run_async(ex)(outer());
        ioc.run();
        BOOST_TEST_EQ(ran, 1u);
        BOOST_TEST_EQ(seen, 1);
        BOOST_TEST_EQ(counter, 1);
    }

    void testNestedPollSeesPostedWork()
    {
        nestedRunSeesPostedWork(0);
    }

    void testNestedPollOneSeesPostedWork()
    {
        nestedRunSeesPostedWork(1);
    }

    void testNestedRunOneSeesPostedWork()
    {
        nestedRunSeesPostedWork(2);
    }

    // The run family, function by function, in a set of fixed
    // situations. Each check compares one line naming the function and
    // what it observed, so a failure shows every value at once.

    enum class run_fn
    {
        run,
        run_one,
        poll,
        poll_one,
        run_for,
        run_one_for,
        run_until,
        run_one_until
    };

    static constexpr run_fn all_run_fns[] = {
        run_fn::run,       run_fn::run_one,      run_fn::poll,
        run_fn::poll_one,  run_fn::run_for,      run_fn::run_one_for,
        run_fn::run_until, run_fn::run_one_until};

    static char const* name(run_fn f)
    {
        switch (f)
        {
        case run_fn::run:
            return "run";
        case run_fn::run_one:
            return "run_one";
        case run_fn::poll:
            return "poll";
        case run_fn::poll_one:
            return "poll_one";
        case run_fn::run_for:
            return "run_for";
        case run_fn::run_one_for:
            return "run_one_for";
        case run_fn::run_until:
            return "run_until";
        case run_fn::run_one_until:
            return "run_one_until";
        }
        return "?";
    }

    static bool runs_one(run_fn f)
    {
        return f == run_fn::run_one || f == run_fn::poll_one ||
            f == run_fn::run_one_for || f == run_fn::run_one_until;
    }

    // run() and run_one() would block forever where nothing completes.
    static bool unbounded(run_fn f)
    {
        return f == run_fn::run || f == run_fn::run_one;
    }

    // The bound only matters to the bounded forms. Situations that end
    // on their own pass a long one, which they never wait out.
    static std::size_t
    call(io_context& ioc, run_fn f, std::chrono::milliseconds bound)
    {
        switch (f)
        {
        case run_fn::run:
            return ioc.run();
        case run_fn::run_one:
            return ioc.run_one();
        case run_fn::poll:
            return ioc.poll();
        case run_fn::poll_one:
            return ioc.poll_one();
        case run_fn::run_for:
            return ioc.run_for(bound);
        case run_fn::run_one_for:
            return ioc.run_one_for(bound);
        case run_fn::run_until:
            return ioc.run_until(std::chrono::steady_clock::now() + bound);
        case run_fn::run_one_until:
            return ioc.run_one_until(std::chrono::steady_clock::now() + bound);
        }
        return 0;
    }

    template<class Tag>
    static constexpr bool is_backend =
        std::is_same_v<std::remove_const_t<decltype(Backend)>, Tag>;

    // Only the reactors leave readiness for a test to wait on: elsewhere
    // the kernel takes the data into the pending read itself.
    static constexpr bool can_await_readiness()
    {
#if BOOST_COROSIO_HAS_URING
        return !is_backend<uring_t>;
#else
        return true;
#endif
    }

    // IOCP reports timer expiry from a thread of its own, so a passed
    // deadline doesn't mean a pass can see it yet.
    static constexpr bool pass_sees_expired_timer()
    {
#if BOOST_COROSIO_HAS_IOCP
        return !is_backend<iocp_t>;
#else
        return true;
#endif
    }

    // IOCP sees a stop only when it reaches the stop's own wakeup, so
    // work queued ahead of it still runs.
    static constexpr bool stop_runs_queued_work()
    {
#if BOOST_COROSIO_HAS_IOCP
        return is_backend<iocp_t>;
#else
        return false;
#endif
    }

    static constexpr std::chrono::milliseconds long_bound{30000};
    static constexpr std::chrono::milliseconds short_bound{20};

    static std::string line(run_fn f, std::string const& observed)
    {
        return std::string(name(f)) + ": " + observed;
    }

    static std::string
    fields(std::initializer_list<std::pair<char const*, long long>> kv)
    {
        std::string out;
        for (auto const& [k, v] : kv)
        {
            if (!out.empty())
                out += ' ';
            out += k;
            out += '=';
            out += std::to_string(v);
        }
        return out;
    }

    void testRunFamilyNoWork()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            auto n = call(ioc, f, long_bound);
            BOOST_TEST_EQ(
                line(f, fields({{"ret", n}, {"stopped", ioc.stopped()}})),
                line(f, fields({{"ret", 0}, {"stopped", 1}})));
        }
    }

    void testRunFamilyPostedWork()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            int ran = 0;
            for (int i = 0; i < 3; ++i)
                post_fn(ioc.get_executor(), [&] { ++ran; });
            auto n               = call(ioc, f, long_bound);
            long long const want = runs_one(f) ? 1 : 3;
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"ran", ran},
                         {"stopped", ioc.stopped()}})),
                line(
                    f,
                    fields(
                        {{"ret", want},
                         {"ran", want},
                         {"stopped", !runs_one(f)}})));
        }
    }

    // Work posted by a handler joins the same call.
    void testRunFamilyChainedPost()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();
            int ran = 0;
            post_fn(ex, [&] {
                ++ran;
                post_fn(ex, [&] { ++ran; });
            });
            auto n               = call(ioc, f, long_bound);
            long long const want = runs_one(f) ? 1 : 2;
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"ran", ran},
                         {"stopped", ioc.stopped()}})),
                line(
                    f,
                    fields(
                        {{"ret", want},
                         {"ran", want},
                         {"stopped", !runs_one(f)}})));
        }
    }

    // A parked read with nothing to read keeps work outstanding.
    void testRunFamilyParkedReadIdle()
    {
        for (auto f : all_run_fns)
        {
            if (unbounded(f))
                continue;
            io_context ioc(Backend);
            auto [s1, s2] = test::must(test::make_socket_pair(ioc));
            char buf[1];
            bool done   = false;
            auto reader = [&]() -> capy::task<> {
                auto [ec, n] =
                    co_await s1.read_some(capy::mutable_buffer(buf, 1));
                std::ignore = ec;
                std::ignore = n;
                done        = true;
            };
            capy::run_async(ioc.get_executor())(reader());
            std::ignore = ioc.poll();

            auto n = call(ioc, f, short_bound);
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"done", done},
                         {"stopped", ioc.stopped()}})),
                line(f, fields({{"ret", 0}, {"done", 0}, {"stopped", 0}})));

            s1.cancel();
            ioc.restart();
            ioc.run();
        }
    }

#if BOOST_COROSIO_POSIX
    // Data already waiting for a parked read is ready work.
    void testRunFamilyParkedReadReady()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            auto [s1, s2] = test::must(test::make_socket_pair(ioc));
            char buf[1];
            bool done   = false;
            auto reader = [&]() -> capy::task<> {
                auto [ec, n] =
                    co_await s1.read_some(capy::mutable_buffer(buf, 1));
                done = !ec && n == 1;
            };
            capy::run_async(ioc.get_executor())(reader());
            std::ignore = ioc.poll();

            char const c = 'x';
            BOOST_TEST_EQ(::send(s2.native_handle(), &c, 1, 0), 1);
            pollfd pfd{};
            pfd.fd     = s1.native_handle();
            pfd.events = POLLIN;
            BOOST_TEST_EQ(::poll(&pfd, 1, -1), 1);

            auto n = call(ioc, f, long_bound);
            if (f == run_fn::poll || f == run_fn::poll_one)
            {
                auto const deadline =
                    std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (n == 0 && std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    n = call(ioc, f, long_bound);
                }
            }
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"done", done},
                         {"stopped", ioc.stopped()}})),
                line(f, fields({{"ret", 1}, {"done", 1}, {"stopped", 1}})));
        }
    }
#endif

    // A timer whose deadline has passed is ready work.
    void testRunFamilyExpiredTimer()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            bool fired    = false;
            auto const tp = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(20);
            auto waiter = [&]() -> capy::task<> {
                auto [ec] = co_await delay(tp);
                fired     = !ec;
            };
            capy::run_async(ioc.get_executor())(waiter());
            std::ignore = ioc.poll();
            // A start slow enough to reach the deadline leaves nothing for
            // the call to do, so this round can't check it.
            if (fired)
                continue;
            std::this_thread::sleep_until(tp);

            auto n = call(ioc, f, long_bound);
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"fired", fired},
                         {"stopped", ioc.stopped()}})),
                line(f, fields({{"ret", 1}, {"fired", 1}, {"stopped", 1}})));
        }
    }

    void testRunFamilyFutureTimer()
    {
        for (auto f : all_run_fns)
        {
            if (unbounded(f))
                continue;
            io_context ioc(Backend);
            std::stop_source stop;
            bool fired  = false;
            auto waiter = [&]() -> capy::task<> {
                auto [ec] = co_await delay(std::chrono::hours(1));
                fired     = !ec;
            };
            capy::run_async(ioc.get_executor(), stop.get_token())(waiter());
            std::ignore = ioc.poll();

            auto n = call(ioc, f, short_bound);
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"fired", fired},
                         {"stopped", ioc.stopped()}})),
                line(f, fields({{"ret", 0}, {"fired", 0}, {"stopped", 0}})));

            stop.request_stop();
            ioc.restart();
            ioc.run();
        }
    }

    void testRunFamilyStoppedWithWork()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            int ran = 0;
            post_fn(ioc.get_executor(), [&] { ++ran; });
            ioc.stop();
            auto n           = call(ioc, f, long_bound);
            int const before = ran;
            bool const st    = ioc.stopped();
            ioc.restart();
            auto n2 = ioc.poll();
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"ran", before},
                         {"stopped", st},
                         {"then_poll", n2},
                         {"ran_after", ran}})),
                line(
                    f,
                    fields(
                        {{"ret", stop_runs_queued_work() ? 1 : 0},
                         {"ran", stop_runs_queued_work() ? 1 : 0},
                         {"stopped", 1},
                         {"then_poll", stop_runs_queued_work() ? 0 : 1},
                         {"ran_after", 1}})));
        }
    }

    void testRunFamilyStopInsideHandler()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();
            int ran = 0;
            post_fn(ex, [&] {
                ++ran;
                ioc.stop();
            });
            post_fn(ex, [&] { ++ran; });
            post_fn(ex, [&] { ++ran; });
            auto n = call(ioc, f, long_bound);
            long long const want =
                stop_runs_queued_work() && !runs_one(f) ? 3 : 1;
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"ret", n},
                         {"ran", ran},
                         {"stopped", ioc.stopped()}})),
                line(
                    f, fields({{"ret", want}, {"ran", want}, {"stopped", 1}})));
        }
    }

    // The exception leaves the call; the context is still usable and
    // the rest of the queue still runs.
    void testRunFamilyThrowingHandler()
    {
        for (auto f : all_run_fns)
        {
            io_context ioc(Backend);
            auto ex      = ioc.get_executor();
            int ran      = 0;
            auto thrower = post_fn(ex, [&] {
                ++ran;
                throw std::runtime_error("handler");
            });
            post_fn(ex, [&] { ++ran; });
            bool threw = false;
            try
            {
                std::ignore = call(ioc, f, long_bound);
            }
            catch (std::runtime_error const&)
            {
                threw = true;
            }
            thrower.destroy();
            bool const st = ioc.stopped();
            auto n2       = ioc.poll();
            // With nothing left, the poll stops the context: the throw
            // didn't leave its work counted.
            BOOST_TEST_EQ(
                line(
                    f,
                    fields(
                        {{"threw", threw},
                         {"stopped", st},
                         {"then_poll", n2},
                         {"ran", ran},
                         {"then_stopped", ioc.stopped()}})),
                line(
                    f,
                    fields(
                        {{"threw", 1},
                         {"stopped", 0},
                         {"then_poll", 1},
                         {"ran", 2},
                         {"then_stopped", 1}})));
        }
    }

    void testStopAndRestart()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        BOOST_TEST(!ioc.stopped());

        // Stop the context
        ioc.stop();
        BOOST_TEST(ioc.stopped());

        // Post work after stop
        post_coro(ex, make_coro(counter));

        // Run should return immediately when stopped
        std::size_t n = ioc.run();
        BOOST_TEST(n == 0);
        BOOST_TEST(counter == 0);

        // Restart
        ioc.restart();
        BOOST_TEST(!ioc.stopped());

        // Now run should work
        n = ioc.run();
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    void testRunOneFor()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // run_one_for with no work - returns immediately and stops context
        std::size_t n = ioc.run_one_for(std::chrono::seconds(30));
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());

        // Must restart before next use
        ioc.restart();

        // With work posted
        post_coro(ex, make_coro(counter));

        n = ioc.run_one_for(std::chrono::seconds(30));
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    void testRunOneUntil()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // run_one_until with no work - returns immediately and stops context
        auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        std::size_t n = ioc.run_one_until(deadline);
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());

        // Must restart before next use
        ioc.restart();

        // Post work and run_one_until
        post_coro(ex, make_coro(counter));

        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        n        = ioc.run_one_until(deadline);
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    // A deadline that has already passed runs nothing and leaves the
    // context as it was, whether or not work is outstanding.
    void testExpiredDeadlineRunsNothing()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        auto const past =
            std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        auto const late = std::chrono::milliseconds(-1);

        BOOST_TEST(ioc.run_one_until(past) == 0);
        BOOST_TEST(ioc.run_until(past) == 0);
        BOOST_TEST(ioc.run_one_for(late) == 0);
        BOOST_TEST(ioc.run_for(late) == 0);
        BOOST_TEST(!ioc.stopped());

        post_coro(ex, make_coro(counter));
        BOOST_TEST(ioc.run_one_until(past) == 0);
        BOOST_TEST(ioc.run_until(past) == 0);
        BOOST_TEST(ioc.run_one_for(late) == 0);
        BOOST_TEST(ioc.run_for(late) == 0);
        BOOST_TEST(counter == 0);
        BOOST_TEST(!ioc.stopped());

        BOOST_TEST(ioc.poll() == 1);
        BOOST_TEST(counter == 1);
    }

    void testRunFor()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        int counter = 0;

        // run_for with no work returns without blocking and stops the
        // context; a wall-clock bound here only flakes under load.
        std::size_t n = ioc.run_for(std::chrono::seconds(30));

        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());

        // Must restart before next use
        ioc.restart();

        // run_for with work
        post_coro(ex, make_coro(counter));
        n = ioc.run_for(std::chrono::seconds(30));
        BOOST_TEST(n == 1);
        BOOST_TEST(counter == 1);
    }

    void testRunForWithOutstandingWork()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Simulate persistent outstanding work (like a listening acceptor)
        ex.on_work_started();

        // Outstanding work keeps the context alive; run_for must return
        // when its timeout elapses rather than block forever. A genuine
        // hang surfaces as a harness timeout, not a wall-clock assert.
        std::size_t n = ioc.run_for(std::chrono::milliseconds(200));
        BOOST_TEST(n == 0);

        ex.on_work_finished();
    }

    void testRunOneForWithOutstandingWork()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        ex.on_work_started();

        // Outstanding work keeps the context alive; run_one_for must
        // return when its timeout elapses rather than block forever. A
        // genuine hang surfaces as a harness timeout, not a wall-clock
        // assert.
        std::size_t n = ioc.run_one_for(std::chrono::milliseconds(200));
        BOOST_TEST(n == 0);

        ex.on_work_finished();
    }

    // A timer armed beyond the bound must not stretch run_for past it.
    // A genuine hang surfaces as a harness timeout.
    void testRunForWithLaterTimer()
    {
        io_context ioc(Backend);
        std::stop_source stop;
        capy::run_async(ioc.get_executor(), stop.get_token())(
            []() -> capy::task<> {
                std::ignore = co_await delay(std::chrono::hours(1));
            }());
        // A bound that has passed runs nothing, so start the waiter here.
        std::ignore = ioc.poll();

        std::ignore = ioc.run_for(std::chrono::milliseconds(50));
        BOOST_TEST(ioc.run_one_for(std::chrono::milliseconds(50)) == 0);

        stop.request_stop();
        ioc.restart();
        ioc.run();
    }

    void testExecutorRunningInThisThread()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        // Not running yet - should return false
        BOOST_TEST(ex.running_in_this_thread() == false);

        // Post work that checks running_in_this_thread
        bool during = false;
        post_coro(ex, make_check_coro(during, ex));
        ioc.run();

        BOOST_TEST(during == true);
    }

    void testRunningInThisThreadAcrossThreadHops()
    {
        constexpr int n = 4;
        io_context a(Backend);
        io_context b(Backend);
        auto exa          = a.get_executor();
        bool inlined[n]   = {};
        bool outlined[n]  = {};
        parking_lot lot;

        // a's thread stays inside run(), so a remains its innermost
        // scheduler while the coroutine resumes here inside b.run().
        exa.on_work_started();
        std::thread ta([&] { a.run(); });
        post_fn(exa, [&] {
            check_running_loop(exa, &lot, inlined, outlined, n).h.resume();
        });
        for (int i = 1; i < n; ++i)
        {
            b.get_executor().post(lot.take());
            b.run();
            b.restart();
        }
        exa.on_work_finished();
        ta.join();

        BOOST_TEST(outlined[0]);
        for (int i = 1; i < n; ++i)
            BOOST_TEST(!outlined[i]);
        for (int i = 0; i < n; ++i)
            BOOST_TEST(inlined[i] == outlined[i]);
    }

    void testRunningInThisThreadLoopCondition()
    {
        constexpr int n = 4;
        io_context b(Backend);
        auto exb = b.get_executor();
        parking_lot lot;
        int rounds = 0;
        std::atomic<bool> in_run{false};
        std::atomic<bool> finished{false};

        // The coroutine starts on t1 before t1 runs b, then resumes only
        // here, where b never runs, so every round must see false.
        exb.on_work_started();
        std::thread t1([&] {
            wait_for_context(exb, &lot, n, &rounds, &finished).h.resume();
            b.run();
        });
        post_fn(exb, [&] { in_run = true; });
        auto h = lot.take();
        while (!in_run)
            std::this_thread::yield();
        for (;;)
        {
            h.resume();
            if (finished)
                break;
            h = lot.take();
        }
        exb.on_work_finished();
        t1.join();

        BOOST_TEST(rounds == n);
    }

    void testMultithreaded()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();
        std::atomic<int> counter{0};
        constexpr int num_threads         = 4;
        constexpr int handlers_per_thread = 100;
        constexpr int total_handlers      = num_threads * handlers_per_thread;

        // Post handlers from multiple threads concurrently
        std::vector<std::thread> posters;
        posters.reserve(num_threads);
        for (int t = 0; t < num_threads; ++t)
        {
            posters.emplace_back([&ex, &counter]() {
                for (int i = 0; i < handlers_per_thread; ++i)
                    post_coro(ex, make_atomic_coro(counter));
            });
        }

        // Wait for all posters to finish
        for (auto& t : posters)
            t.join();

        // Run with multiple threads
        std::vector<std::thread> runners;
        runners.reserve(num_threads);
        for (int t = 0; t < num_threads; ++t)
            runners.emplace_back([&ioc]() { ioc.run(); });

        // Wait for all runners to complete
        for (auto& t : runners)
            t.join();

        BOOST_TEST(counter.load() == total_handlers);
    }

    void testHintOneIsThreadSafe()
    {
        // Regression for #310: a plain concurrency_hint of 1 must NOT
        // enable lockless mode. Cross-thread post() into a hint==1
        // context must remain thread-safe (TSan-clean); lockless mode is
        // reachable only via io_context_options::locking.
        io_context ioc(Backend, 1);
        auto ex = ioc.get_executor();
        std::atomic<int> counter{0};
        constexpr int num_threads         = 4;
        constexpr int handlers_per_thread = 100;
        constexpr int total_handlers      = num_threads * handlers_per_thread;

        // Post handlers from multiple threads concurrently.
        std::vector<std::thread> posters;
        posters.reserve(num_threads);
        for (int t = 0; t < num_threads; ++t)
        {
            posters.emplace_back([&ex, &counter]() {
                for (int i = 0; i < handlers_per_thread; ++i)
                    post_coro(ex, make_atomic_coro(counter));
            });
        }
        for (auto& t : posters)
            t.join();

        // Run with multiple threads.
        std::vector<std::thread> runners;
        runners.reserve(num_threads);
        for (int t = 0; t < num_threads; ++t)
            runners.emplace_back([&ioc]() { ioc.run(); });
        for (auto& t : runners)
            t.join();

        BOOST_TEST(counter.load() == total_handlers);
    }

    void testHintOneWakesPeers()
    {
        // Regression: at concurrency_hint == 1 in the default (safe) tier,
        // multiple run() threads must still be utilized. Internally-generated
        // work has to wake parked peers — the one_thread wake-elision must NOT
        // be engaged by the hint (only by a lockless tier). Each gate holds
        // until two gates overlap, so peak >= 2 is reachable only if a parked
        // peer is woken; if the hint wrongly elides peer wakeups the gates run
        // sequentially (each times out) and peak stays 1.
        constexpr int num_gates   = 4;
        constexpr int num_threads = 4;
        io_context ioc(Backend, 1);

        gate_state st;
        st.release_at = 2;

        // A leader runs on one thread, lets the other run() threads park,
        // then generates the gates from inside the loop (internal work).
        auto leader = [](io_context::executor_type ex, gate_state& state,
                         int gates) -> capy::task<> {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            for (int i = 0; i < gates; ++i)
                ex.post(make_gate(state));
            co_return;
        };
        capy::run_async(ioc.get_executor())(
            leader(ioc.get_executor(), st, num_gates));

        std::vector<std::thread> runners;
        runners.reserve(num_threads);
        for (int t = 0; t < num_threads; ++t)
            runners.emplace_back([&ioc]() { ioc.run(); });
        for (auto& t : runners)
            t.join();

        BOOST_TEST(st.peak >= 2);
    }

    void testMultithreadedStress()
    {
        // Stress test: multiple iterations of post-then-run with multiple threads
        constexpr int iterations             = 10;
        constexpr int num_threads            = 4;
        constexpr int handlers_per_iteration = 100;

        for (int iter = 0; iter < iterations; ++iter)
        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();
            std::atomic<int> counter{0};

            // Post all handlers first
            for (int i = 0; i < handlers_per_iteration; ++i)
                post_coro(ex, make_atomic_coro(counter));

            // Run with multiple threads
            std::vector<std::thread> runners;
            runners.reserve(num_threads);
            for (int t = 0; t < num_threads; ++t)
                runners.emplace_back([&ioc]() { ioc.run(); });

            for (auto& t : runners)
                t.join();

            auto count = counter.load();
            if (count != handlers_per_iteration)
            {
                std::ostringstream ss;
                ss << "iteration " << iter << ": counter=" << count
                   << ", expected=" << handlers_per_iteration;
                BOOST_ERROR(ss.str().c_str());
            }
        }
    }

    // Ready work never lets the queue drain, so I/O completions must
    // still be reaped between handlers.
    void testRepostingHandlerDoesNotStarveIo()
    {
        io_context ioc(Backend);
        auto ex     = ioc.get_executor();
        auto [a, b] = test::must(test::make_socket_pair(ioc));

        bool done = false;
        post_coro(ex, spin_until(ex, done));

        auto reader = [&]() -> capy::task<> {
            char buf[1];
            auto [ec, n] = co_await b.read_some(capy::mutable_buffer(buf, 1));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 1u);
            done = true;
        };
        auto writer = [&]() -> capy::task<> {
            char const c = 'x';
            auto [ec, n] = co_await a.write_some(capy::const_buffer(&c, 1));
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(n, 1u);
        };
        capy::run_async(ex)(reader());
        capy::run_async(ex)(writer());

        ioc.run();
        BOOST_TEST(done);
    }

    // In the fully lockless tier, coroutines that keep resuming one
    // another never let the queue drain, so timers must still be served
    // between handlers.
    void testUnsafeBusyQueueDoesNotStarveTimers()
    {
        io_context_options opts;
        opts.locking = locking_mode::unsafe;
        io_context ioc(Backend, opts, 1);
        auto ex = ioc.get_executor();

        bool fired = false;
        bool seen  = false;

        auto timer = [&]() -> capy::task<> {
            std::ignore = co_await delay(std::chrono::milliseconds(1));
            fired       = true;
        };
        // Gives up after five seconds, so a starved timer fails the test
        // instead of hanging it.
        auto spinner = [&]() -> capy::task<> {
            auto const give_up =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!fired && std::chrono::steady_clock::now() < give_up)
                std::ignore =
                    co_await capy::when_all(ready_task(), ready_task());
            seen = fired;
        };
        capy::run_async(ex)(timer());
        capy::run_async(ex)(spinner());

        ioc.run();
        BOOST_TEST(seen);
    }

    void testWhenAllSetEvent()
    {
        io_context ctx;
        bool finished = false;

        capy::run_async(ctx.get_executor())(when_all_set_event_main(finished));
        ctx.run();

        BOOST_TEST(finished);
    }

    void testShutdownDestroysPostedCoroutineFrames()
    {
        int destroyed = 0;

        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            post_coro(ex, make_destroy_coro(destroyed));
            post_coro(ex, make_destroy_coro(destroyed));
            post_coro(ex, make_destroy_coro(destroyed));

            // io_context destructor triggers shutdown
        }

        BOOST_TEST_EQ(destroyed, 3);
    }

    // Exercises scheduler shutdown drain on posted coroutine chains.
    void testContinuationOpDestroyOnShutdown()
    {
        int destroyed = 0;

        // Chain states live outside the io_context scope; the scheduler
        // links them through their own work_node::next slot and destroys
        // their coroutine frames on shutdown.
        capy::chain_state st1;
        capy::chain_state st2;
        st1.bind_root(make_destroy_coro(destroyed));
        st1.arm_root();
        st2.bind_root(make_destroy_coro(destroyed));
        st2.arm_root();

        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            ex.post(capy::coro_chain::from_address(&st1));
            ex.post(capy::coro_chain::from_address(&st2));

            // io_context destructor drains the ready queue and unwinds
            // each queued coro_chain.
        }

        BOOST_TEST_EQ(destroyed, 2);
    }

    // Exercises the `rel_time > 1s` clamp branch in run_one_until.
    // With no work and a deadline >1s in the future, the inner loop
    // iterates with rel_time clamped to 1s before returning 0.
    void testRunOneUntilLongDeadlineNoWork()
    {
        io_context ioc(Backend);

        // Deadline >1s but tiny outstanding work so wait_one is not
        // entered: scheduler is empty, wait_one immediately stops and
        // returns 0. The outer run_one_until loop still enters with
        // rel_time > 1s, hitting the clamp branch.
        auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::size_t n = ioc.run_one_until(deadline);
        BOOST_TEST(n == 0);
        BOOST_TEST(ioc.stopped());
    }

    // MT-mode test that exercises conditionally_enabled_event::wait_for()
    // and cross-thread notify_one(). A work guard keeps run_for inside its
    // wait_for; main posts 8 handlers from a different thread, each of
    // which triggers notify_one. Main polls counter until all handlers
    // have run, then releases the work guard so run_for exits. The
    // assertion depends only on the completed work, not on wall-clock
    // timing.
    void testMultithreadedNotifyAndWaitFor()
    {
        io_context ioc(Backend); // default hint => MT mode
        auto ex = ioc.get_executor();
        std::atomic<int> counter{0};

        // Work guard prevents run_for from short-circuiting on an
        // empty queue before main posts any work.
        ex.on_work_started();

        std::thread runner([&]() {
            // 5s ceiling is a safety net only; we release the guard
            // below as soon as work is drained.
            std::ignore = ioc.run_for(std::chrono::seconds(5));
        });

        for (int i = 0; i < 8; ++i)
            post_coro(ex, make_atomic_coro(counter));

        while (counter.load() < 8)
            std::this_thread::yield();

        ex.on_work_finished();
        runner.join();

        BOOST_TEST_EQ(counter.load(), 8);
    }

#if BOOST_COROSIO_POSIX
    void testZeroThreadPoolSizeThrows()
    {
        io_context_options opts;
        opts.thread_pool_size = 0;
        bool threw            = false;
        try
        {
            io_context ioc(opts);
        }
        catch (std::invalid_argument const&)
        {
            threw = true;
        }
        BOOST_TEST(threw);
    }
#endif

#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_KQUEUE || \
    BOOST_COROSIO_HAS_SELECT
    void testReactorOptionOutOfRange()
    {
        io_context_options events;
        events.max_events_per_poll = 0;
        BOOST_TEST_THROWS(io_context(Backend, events), std::invalid_argument);

        io_context_options events_max;
        events_max.max_events_per_poll =
            static_cast<unsigned>((std::numeric_limits<int>::max)()) + 1u;
        BOOST_TEST_THROWS(
            io_context(Backend, events_max), std::invalid_argument);

#if BOOST_COROSIO_HAS_EPOLL
        // Accepted here, epoll would fail every wait.
        io_context_options events_epoll;
        events_epoll.max_events_per_poll = static_cast<unsigned>(
            (std::numeric_limits<int>::max)() / sizeof(epoll_event) + 1);
        BOOST_TEST_THROWS(
            io_context(Backend, events_epoll), std::invalid_argument);
#endif

    }
#endif

    // A run call leaves the thread's frame allocator as it found it, so a
    // coroutine created afterwards never uses a resource that died with
    // the frames it ran.
    template<class Drive>
    void checkFrameAllocatorRestored(Drive drive)
    {
        io_context ioc(Backend);
        auto* before = capy::get_current_frame_allocator();
        auto t       = []() -> capy::task<> { co_return; };
        capy::run_async(ioc.get_executor(), std::allocator<std::byte>{})(t());
        drive(ioc);
        BOOST_TEST(capy::get_current_frame_allocator() == before);
    }

    void testRunRestoresFrameAllocator()
    {
        checkFrameAllocatorRestored([](io_context& c) { std::ignore = c.run(); });
        checkFrameAllocatorRestored(
            [](io_context& c) { std::ignore = c.run_one(); });
        checkFrameAllocatorRestored([](io_context& c) { std::ignore = c.poll(); });
        checkFrameAllocatorRestored(
            [](io_context& c) { std::ignore = c.poll_one(); });
        checkFrameAllocatorRestored([](io_context& c) {
            std::ignore = c.run_for(std::chrono::seconds(5));
        });
    }

    void run()
    {
#if BOOST_COROSIO_POSIX
        testZeroThreadPoolSizeThrows();
#endif
#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_KQUEUE || \
    BOOST_COROSIO_HAS_SELECT
        testReactorOptionOutOfRange();
#endif
        testConstruction();
        testRunRestoresFrameAllocator();
        testConstructionWithOptions();
        testConstructionWithThreadPoolSize();
        testConstructionWithSkipOnSuccess();
        testInlineBudgetOutOfRange();
        testConstructionSingleThreaded();
        testConstructionUnsafeIo();
        testUnsafeIoDestroyedOnAnotherThread();
        testEffectiveConcurrencyHint();
        testGetExecutor();
        testRun();
        testRunOne();
        testPoll();
        testPollOne();
        testNestedPollSeesPostedWork();
        testNestedPollOneSeesPostedWork();
        testNestedRunOneSeesPostedWork();
        testRunFamilyNoWork();
        testRunFamilyPostedWork();
        testRunFamilyChainedPost();
        testRunFamilyParkedReadIdle();
#if BOOST_COROSIO_POSIX
        if constexpr (can_await_readiness())
            testRunFamilyParkedReadReady();
#endif
        if constexpr (pass_sees_expired_timer())
            testRunFamilyExpiredTimer();
        testRunFamilyFutureTimer();
        testRunFamilyStoppedWithWork();
        testRunFamilyStopInsideHandler();
        testRunFamilyThrowingHandler();
        testStopAndRestart();
        testRunOneFor();
        testRunOneUntil();
        testExpiredDeadlineRunsNothing();
        testRunOneUntilLongDeadlineNoWork();
        testRunFor();
        testRunForWithOutstandingWork();
        testRunOneForWithOutstandingWork();
        testRunForWithLaterTimer();
        testExecutorRunningInThisThread();
        testRunningInThisThreadAcrossThreadHops();
        testRunningInThisThreadLoopCondition();
        testMultithreaded();
        testHintOneIsThreadSafe();
        testHintOneWakesPeers();
        testMultithreadedStress();
        testMultithreadedNotifyAndWaitFor();
        testWhenAllSetEvent();
        testRepostingHandlerDoesNotStarveIo();
        testUnsafeBusyQueueDoesNotStarveTimers();
        testShutdownDestroysPostedCoroutineFrames();
        testContinuationOpDestroyOnShutdown();
    }
};

COROSIO_BACKEND_TESTS(io_context_test, "boost.corosio.io_context")

// Backend-parameterized tests for shutdown paths that differ per backend
template<auto Backend>
struct io_context_shutdown_test
{
    void testShutdownDestroysPostedCoroutineFrames()
    {
        int destroyed = 0;

        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            post_coro(ex, make_destroy_coro(destroyed));
            post_coro(ex, make_destroy_coro(destroyed));
            post_coro(ex, make_destroy_coro(destroyed));
        }

        BOOST_TEST_EQ(destroyed, 3);
    }

    // A stopped context still owns what was posted after the stop: its
    // shutdown destroys those frames even though the stop's own wakeup
    // is queued ahead of them.
    void testShutdownAfterStopDestroysPostedFrames()
    {
        int destroyed = 0;

        {
            io_context ioc(Backend);
            auto ex = ioc.get_executor();

            ioc.stop();
            post_coro(ex, make_destroy_coro(destroyed));
            post_coro(ex, make_destroy_coro(destroyed));
        }

        BOOST_TEST_EQ(destroyed, 2);
    }

    void testConstructionWithBackendAndOptions()
    {
        // Exercises the templated io_context(Backend, options, hint)
        // constructor that runs apply_options_pre_/_post_.
        io_context_options opts;
        opts.max_events_per_poll   = 64;
        opts.inline_budget_initial = 4;
        opts.inline_budget_max     = 16;
        opts.unassisted_budget     = 4;

        io_context ioc(Backend, opts, 2);
        BOOST_TEST(!ioc.stopped());
    }

    // run_for / run_one_for with extreme durations must saturate the
    // deadline rather than overflowing steady_clock::time_point.
    void testRunForMaxDuration()
    {
        io_context ioc(Backend);
        auto ex = ioc.get_executor();

        bool ran1 = false;
        capy::run_async(ex)([](bool& f) -> capy::task<> {
            f = true;
            co_return;
        }(ran1));
        std::size_t n1 = ioc.run_for((std::chrono::hours::max)());
        BOOST_TEST(ran1);
        BOOST_TEST_GE(n1, 1u);

        ioc.restart();
        bool ran2 = false;
        capy::run_async(ex)([](bool& f) -> capy::task<> {
            f = true;
            co_return;
        }(ran2));
        std::size_t n2 = ioc.run_one_for((std::chrono::hours::max)());
        BOOST_TEST(ran2);
        BOOST_TEST_EQ(n2, 1u);
    }

    void run()
    {
        testShutdownDestroysPostedCoroutineFrames();
        testShutdownAfterStopDestroysPostedFrames();
        testConstructionWithBackendAndOptions();
        testRunForMaxDuration();
    }
};

COROSIO_BACKEND_TESTS(
    io_context_shutdown_test, "boost.corosio.io_context_shutdown")

struct conditionally_enabled_mutex_test
{
    void run()
    {
        using mutex_t = detail::conditionally_enabled_mutex;
        using lock_t  = mutex_t::scoped_lock;
        using event_t = detail::conditionally_enabled_event;

        static_assert(sizeof(lock_t) <= 2 * sizeof(void*));
        static_assert(noexcept(std::declval<lock_t&>().unlock()));

        {
            mutex_t m(false);
            lock_t lk(m);
            BOOST_TEST(!lk.owns_lock());
            lk.lock();
            BOOST_TEST(!lk.owns_lock());
            lk.unlock();
            BOOST_TEST(!lk.owns_lock());
        }

        {
            mutex_t m(true);
            event_t ev(true);
            bool ready = false;
            bool woke  = false;

            std::thread waiter([&]() {
                lock_t lk(m);
                BOOST_TEST(lk.owns_lock());
                while (!ready)
                    ev.wait(lk);
                BOOST_TEST(lk.owns_lock());
                woke = true;
            });

            {
                lock_t lk(m);
                BOOST_TEST(lk.owns_lock());
                ready = true;
                ev.notify_one();
                lk.unlock();
                BOOST_TEST(!lk.owns_lock());
                lk.lock();
                BOOST_TEST(lk.owns_lock());
            }

            waiter.join();
            BOOST_TEST(woke);
        }
    }
};

TEST_SUITE(
    conditionally_enabled_mutex_test,
    "boost.corosio.conditionally_enabled_mutex");

} // namespace boost::corosio
