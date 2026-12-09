//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/backend.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <optional>
#include <system_error>
#include <tuple>

#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include "test_suite.hpp"

namespace boost::corosio {

struct uring_limits_test
{
    // The SQE length is 32 bits; a buffer of exactly 4 GiB must not
    // reach the kernel as a zero-length read, which reports EOF.
    void testFourGiBSingleBufferRead()
    {
        std::size_t const n = std::size_t(1) << 32;
        void* p             = ::mmap(
            nullptr, n, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED)
            return;

        io_context ioc(uring);
        local_stream_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));
        std::error_code rec;
        std::size_t rn = 0;
        auto reader    = [&]() -> capy::task<> {
            auto [ec, m] = co_await a.read_some(capy::mutable_buffer(p, n));
            rec          = ec;
            rn           = m;
        };
        auto writer = [&]() -> capy::task<> {
            std::ignore = co_await b.write_some(capy::const_buffer("x", 1));
        };
        // Parked first, so the read goes through the ring.
        capy::run_async(ioc.get_executor())(reader());
        capy::run_async(ioc.get_executor())(writer());
        ioc.run();
        ::munmap(p, n);
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(rn, 1u);
    }

    // With SQPOLL, submitting frees no slots until the kernel thread
    // consumes them; a burst larger than the ring must wait for that,
    // not fail ordinary reads with EAGAIN.
    void testSqpollBurstLargerThanRing()
    {
        constexpr int n = 1000;
        rlimit old{};
        ::getrlimit(RLIMIT_NOFILE, &old);
        rlimit want = old;
        want.rlim_cur =
            (std::max)(old.rlim_cur, (std::min)(old.rlim_max, rlim_t(4) * n));
        ::setrlimit(RLIMIT_NOFILE, &want);
        struct restore
        {
            rlimit r;
            ~restore()
            {
                ::setrlimit(RLIMIT_NOFILE, &r);
            }
        } guard{old};
        if (want.rlim_cur < rlim_t(4) * n)
            return;

        io_context_options opts;
        opts.enable_sqpoll = true;
        std::optional<io_context> ioc;
        try
        {
            ioc.emplace(uring, opts);
        }
        catch (std::system_error const&)
        {
            // SQPOLL needs privileges some environments withhold.
            return;
        }

        std::deque<local_stream_socket> as, bs;
        for (int i = 0; i < n; ++i)
        {
            as.emplace_back(*ioc);
            bs.emplace_back(*ioc);
            BOOST_TEST(!connect_pair(as.back(), bs.back()));
        }

        int ok      = 0;
        auto reader = [](local_stream_socket& s, int& ok_out) -> capy::task<> {
            char c;
            auto [ec, m] = co_await s.read_some(capy::mutable_buffer(&c, 1));
            if (!ec && m == 1)
                ++ok_out;
        };
        for (auto& s : as)
            capy::run_async(ioc->get_executor())(reader(s, ok));
        auto writer =
            [](std::deque<local_stream_socket>& peers) -> capy::task<> {
            for (auto& peer : peers)
                std::ignore = ::write(peer.native_handle(), "x", 1);
            co_return;
        };
        capy::run_async(ioc->get_executor())(writer(bs));
        ioc->run_for(std::chrono::seconds(30));
        BOOST_TEST_EQ(ok, n);
    }

    void run()
    {
        testFourGiBSingleBufferRead();
        testSqpollBurstLargerThanRing();
    }
};

TEST_SUITE(uring_limits_test, "boost.corosio.native.uring_limits");

} // namespace boost::corosio

#endif
