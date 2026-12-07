//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "test_suite.hpp"

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/backend.hpp>
#include <boost/corosio/native/native_io_context.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <liburing.h>
#include <poll.h>
#include <unistd.h>

namespace boost::corosio {

namespace {

struct uring_shutdown_context : native_io_context<uring>
{
    detail::uring_scheduler* scheduler() noexcept
    {
        return static_cast<detail::uring_scheduler*>(sched_);
    }
};

struct test_uring_op : detail::uring_op
{
    std::atomic<int> completions{0};
    std::atomic<int> last_res{0};

    static void on_post(void*, detail::scheduler_op*, std::uint32_t, std::uint32_t)
    {
    }

    static void on_cqe(
        detail::uring_op* base,
        int res,
        unsigned,
        capy::work_queue&) noexcept
    {
        auto* self = static_cast<test_uring_op*>(base);
        self->last_res.store(res, std::memory_order_release);
        self->completions.fetch_add(1, std::memory_order_acq_rel);
    }

    test_uring_op() noexcept
        : detail::uring_op(&on_post, &on_cqe)
    {
    }
};

struct pipe_pair
{
    int fds[2]{-1, -1};

    pipe_pair() noexcept
    {
        std::ignore = ::pipe(fds);
    }

    ~pipe_pair() noexcept
    {
        if (fds[0] >= 0)
            ::close(fds[0]);
        if (fds[1] >= 0)
            ::close(fds[1]);
    }

    pipe_pair(pipe_pair const&)            = delete;
    pipe_pair& operator=(pipe_pair const&) = delete;
};

} // namespace

struct uring_shutdown_test
{
    // shutdown() must cancel ALL in-flight requests in the ring
    // (IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL), not just one.
    // Without IORING_ASYNC_CANCEL_ALL, the kernel cancels at most one request
    // (often the wakeup_eventfd_ multishot poll) and leaves remaining user
    // requests armed, blocking shutdown() indefinitely.
    void testShutdownCancelsMultipleInflightOps()
    {
        pipe_pair p1;
        pipe_pair p2;
        BOOST_TEST(p1.fds[0] >= 0 && p1.fds[1] >= 0);
        BOOST_TEST(p2.fds[0] >= 0 && p2.fds[1] >= 0);

        uring_shutdown_context ctx;
        auto* sched = ctx.scheduler();
        auto* ring  = sched->ring();

        test_uring_op op1;
        test_uring_op op2;
        char buf1[8]{};
        char buf2[8]{};

        {
            detail::uring_scheduler::lock_type lock(sched->ring_mutex());

            auto* sqe1 = ::io_uring_get_sqe(ring);
            BOOST_TEST(sqe1 != nullptr);
            ::io_uring_prep_read(sqe1, p1.fds[0], buf1, sizeof(buf1), 0);
            ::io_uring_sqe_set_data(sqe1, static_cast<detail::uring_op*>(&op1));
            op1.sqe_set.store(true, std::memory_order_release);
            sched->inflight_inc();

            auto* sqe2 = ::io_uring_get_sqe(ring);
            BOOST_TEST(sqe2 != nullptr);
            ::io_uring_prep_read(sqe2, p2.fds[0], buf2, sizeof(buf2), 0);
            ::io_uring_sqe_set_data(sqe2, static_cast<detail::uring_op*>(&op2));
            op2.sqe_set.store(true, std::memory_order_release);
            sched->inflight_inc();

            int const submitted = ::io_uring_submit(ring);
            BOOST_TEST_EQ(submitted, 2);
        }

        BOOST_TEST_EQ(sched->inflight(), 2);

        std::mutex m;
        std::condition_variable cv;
        bool shutdown_done = false;

        std::thread t([&] {
            sched->shutdown();
            {
                std::lock_guard<std::mutex> lk(m);
                shutdown_done = true;
            }
            cv.notify_one();
        });

        bool finished_in_time = false;
        {
            std::unique_lock<std::mutex> lk(m);
            finished_in_time = cv.wait_for(
                lk, std::chrono::seconds(2), [&] { return shutdown_done; });
        }

        if (!finished_in_time)
        {
            // Unblock any stuck reads so the thread can exit cleanly.
            char const byte = 1;
            std::ignore = ::write(p1.fds[1], &byte, 1);
            std::ignore = ::write(p2.fds[1], &byte, 1);
        }
        t.join();

        BOOST_TEST(finished_in_time);
        BOOST_TEST_EQ(sched->inflight(), 0);
        BOOST_TEST_EQ(op1.completions.load(std::memory_order_acquire), 1);
        BOOST_TEST_EQ(op2.completions.load(std::memory_order_acquire), 1);
        if (finished_in_time)
        {
            BOOST_TEST_EQ(
                op1.last_res.load(std::memory_order_acquire), -ECANCELED);
            BOOST_TEST_EQ(
                op2.last_res.load(std::memory_order_acquire), -ECANCELED);
        }
    }

    // Cancelling wakeup_eventfd_ and signal_pipe_read_fd_ multishot polls
    // during shutdown() must NOT re-arm either poll in the SQ.
    void testShutdownDoesNotRearmMultishotPolls()
    {
        pipe_pair sig_pipe;
        BOOST_TEST(sig_pipe.fds[0] >= 0 && sig_pipe.fds[1] >= 0);

        uring_shutdown_context ctx;
        auto* sched = ctx.scheduler();
        auto* ring  = sched->ring();

        auto ec = sched->register_signal_reader(sig_pipe.fds[0]);
        BOOST_TEST(!ec);

        sched->shutdown();

        BOOST_TEST_EQ(sched->inflight(), 0);
        BOOST_TEST_EQ(::io_uring_sq_ready(ring), 0u);
    }

    // Submitting more concurrent in-flight ops than the CQ holds forces
    // io_uring_wait_cqe_timeout to return -EBUSY during shutdown() once
    // IORING_ASYNC_CANCEL_ALL cancels them all; shutdown() must drain
    // the CQ and continue until inflight() reaches zero.
    void testShutdownDrainsOverflowedCq()
    {
        constexpr int count = 600;
        pipe_pair p;
        BOOST_TEST(p.fds[0] >= 0 && p.fds[1] >= 0);

        std::vector<std::unique_ptr<test_uring_op>> ops;
        ops.reserve(count);
        for (int i = 0; i < count; ++i)
            ops.push_back(std::make_unique<test_uring_op>());

        {
            uring_shutdown_context ctx;
            auto* sched = ctx.scheduler();
            auto* ring  = sched->ring();

            {
                detail::uring_scheduler::lock_type lock(sched->ring_mutex());
                for (int i = 0; i < count; ++i)
                {
                    auto* sqe = ::io_uring_get_sqe(ring);
                    if (!sqe)
                    {
                        BOOST_TEST_GE(::io_uring_submit(ring), 0);
                        sqe = ::io_uring_get_sqe(ring);
                    }
                    BOOST_TEST(sqe != nullptr);
                    ::io_uring_prep_poll_add(sqe, p.fds[0], POLLIN);
                    ::io_uring_sqe_set_data(
                        sqe, static_cast<detail::uring_op*>(ops[i].get()));
                    ops[i]->sqe_set.store(true, std::memory_order_release);
                    sched->inflight_inc();
                }
                BOOST_TEST_GE(::io_uring_submit(ring), 0);
            }

            BOOST_TEST_EQ(sched->inflight(), count);

            sched->shutdown();
            BOOST_TEST_EQ(sched->inflight(), 0);
        }

        int completed = 0;
        for (auto const& op : ops)
            completed += op->completions.load(std::memory_order_acquire);
        BOOST_TEST_EQ(completed, count);
    }

    void run()
    {
        testShutdownCancelsMultipleInflightOps();
        testShutdownDoesNotRearmMultishotPolls();
        testShutdownDrainsOverflowedCq();
    }
};

TEST_SUITE(uring_shutdown_test, "boost.corosio.native.uring.shutdown");

} // namespace boost::corosio

#endif
