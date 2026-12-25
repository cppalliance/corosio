//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "fault.hpp"
#include "fault_test_utils.hpp"
#include "context.hpp"
#include "must.hpp"
#include "test_suite.hpp"
#include "test_utils.hpp"

#include <boost/corosio/delay.hpp>
#include <boost/corosio/detail/timer.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include "temp_path.hpp"
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <coroutine>
#include <cstdio>
#include <limits>
#include <thread>
#include <optional>
#include <system_error>
#include <tuple>

#if BOOST_COROSIO_HAS_IOCP

// Some Windows SDKs still ship winsock2.h without the AF_UNIX name the
// library's own sources spell out the same way.
#ifndef AF_UNIX
#define AF_UNIX 1
#endif

namespace boost::corosio::test::fault {

namespace {

endpoint
loopback()
{
    return endpoint(ipv4_address::loopback(), 0);
}

// Reach win_scheduler::post(work_item&&) without a heap allocation,
// which is the overload whose PostQueuedCompletionStatus failure has a
// fallback of its own.
struct post_awaitable
{
    bool await_ready() const noexcept
    {
        return false;
    }

    void
    await_suspend(std::coroutine_handle<> h, capy::await_context const* env) noexcept
    {
        env->executor.post(env->park(h));
    }

    void await_resume() const noexcept {}
};

// An operation nothing completes parks forever, and a run loop that
// never returns reads as a job timeout on CI rather than as a failure.
// This turns that into an assertion.
capy::task<>
stop_guard(io_context& ioc, bool& expired)
{
    std::ignore = co_await corosio::delay(std::chrono::seconds(2));
    expired     = true;
    ioc.stop();
}

// Run a 1 ms delay on `ioc` and say whether it completed. The run is
// bounded so that a lost wakeup fails rather than hangs.
bool
run_delay(io_context& ioc)
{
    bool done = false;
    auto body = [&]() -> capy::task<> {
        auto [ec] = co_await corosio::delay(std::chrono::milliseconds(1));
        done      = !ec;
    };
    capy::run_async(ioc.get_executor())(body());
    ioc.run_for(std::chrono::seconds(10));
    return done;
}

// Wait until the provider reports the error condition on `s`, and say
// whether it ever did. A round that never carried it is a premise the
// caller did not have rather than a failure of the code under test.
bool
wait_for_poll_error(tcp_socket& s)
{
    constexpr SHORT err_bits = POLLERR | POLLHUP | POLLNVAL;
    WSAPOLLFD pfd{};
    pfd.fd     = static_cast<SOCKET>(s.native_handle());
    pfd.events = POLLWRNORM;
    for (int i = 0; i < 200; ++i)
    {
        pfd.revents = 0;
        if (::WSAPoll(&pfd, 1, 10) > 0 && (pfd.revents & err_bits) != 0)
            return true;
    }
    return false;
}

} // namespace

/* Faults on the IOCP backend itself: the scheduler, its completion
   dequeue, the socket services and the readiness waits. The
   file, resolver, host_name and signal paths live in win_faults.cpp.
*/
struct iocp_faults
{
    void testSchedulerConstructFails()
    {
        // Winsock is started once per process and released when the
        // last service goes, so this only fires while no io_context is
        // alive. The resolver service that starts it is built inside
        // the scheduler's constructor, after the completion port: the
        // port is the scheduler's to release on the way out.
        //
        // A lost port is exactly one handle per attempt, so the run is
        // twice as long as the growth it allows: sixteen attempts have
        // to stay under the eight handles of ambient drift the default
        // shape tolerates.
        expect_no_handle_leak(
            [] {
                fault_scope f(sys::WSAStartup, WSAEAFNOSUPPORT);
                expect_system_error(
                    [] { io_context ioc(iocp); },
                    std::errc::address_family_not_supported);
                BOOST_TEST(f.fired());
            },
            16, 8);
        {
            // The scheduler's own port: CreateIoCompletionPort with
            // INVALID_HANDLE_VALUE.
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            expect_system_error(
                [] { io_context ioc(iocp); }, win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(f.fired());
        }
    }

    // A waitable timer or timer thread the first timer cannot get
    // leaves timers to the completion-port wait timeout instead. The
    // first timer is often made inside a delay's await_suspend, where a
    // throw could only terminate.
    void testFirstTimerWithoutTimerThread()
    {
        auto delay_completes = [](sys which, int err) {
            expect_no_handle_leak(
                [&] {
                    io_context ioc(iocp);
                    bool done = false;
                    auto body = [&]() -> capy::task<> {
                        auto [ec] = co_await corosio::delay(
                            std::chrono::milliseconds(1));
                        done = !ec;
                    };
                    // An ntdll without the wait packet leaves timers
                    // to the timer thread.
                    fault_scope no_packet(
                        sys::GetProcAddress, ERROR_PROC_NOT_FOUND);
                    // The high-resolution creation comes first; the
                    // plain one is reached only once that is refused.
                    fault_scope flag(
                        sys::CreateWaitableTimerExW, ERROR_INVALID_PARAMETER);
                    fault_scope f(which, err);
                    capy::run_async(ioc.get_executor())(body());
                    // Bounds a hang, not a timing assertion.
                    ioc.run_for(std::chrono::seconds(10));
                    BOOST_TEST(no_packet.fired());
                    BOOST_TEST(flag.fired());
                    BOOST_TEST(f.fired());
                    BOOST_TEST(done);
                },
                16, 8);
        };
        delay_completes(sys::CreateWaitableTimerW, ERROR_NOT_ENOUGH_MEMORY);
        // The waitable timer exists when the thread is refused; it is
        // closed, not left open and unwatched.
        if (hook_is_live(sys::pthread_create))
            delay_completes(sys::pthread_create, ERROR_MAX_THRDS_REACHED);
    }

    // A system older than Windows 10 version 1803 refuses the
    // high-resolution flag; the plain timer serves there.
    void testTimerWithoutHighResolution()
    {
        io_context ioc(iocp);
        fault_scope flag(sys::CreateWaitableTimerExW, ERROR_INVALID_PARAMETER);
        // Counts this thread's calls; the one it would fail is never
        // reached.
        fault_scope plain(
            sys::CreateWaitableTimerW, ERROR_NOT_ENOUGH_MEMORY, 1u << 30);
        BOOST_TEST(run_delay(ioc));
        BOOST_TEST(flag.fired());
        BOOST_TEST_EQ(plain.count(), 1u);
    }

    // The kernel queues a timer's expiry to the port through the wait
    // packet, so timers start no thread.
    void testTimerStartsNoThread()
    {
        if (!hook_is_live(sys::pthread_create))
        {
            skip_dead_hook("pthread_create");
            return;
        }
        io_context ioc(iocp);
        // Counts this thread's calls; the one it would fail is never
        // reached.
        fault_scope threads(
            sys::pthread_create, ERROR_MAX_THRDS_REACHED, 1u << 30);
        BOOST_TEST(run_delay(ioc));
        BOOST_TEST_EQ(threads.count(), 0u);
    }

    // An ntdll without the wait packet, or a packet that cannot be
    // created or attached, leaves timers to the timer thread.
    void testTimerThreadWithoutWaitPacket()
    {
        if (!hook_is_live(sys::pthread_create))
        {
            skip_dead_hook("pthread_create");
            return;
        }
        auto thread_serves = [](sys which) {
            expect_no_handle_leak(
                [&] {
                    io_context ioc(iocp);
                    fault_scope f(which, ERROR_PROC_NOT_FOUND);
                    // Counts this thread's calls; the one it would
                    // fail is never reached.
                    fault_scope threads(
                        sys::pthread_create, ERROR_MAX_THRDS_REACHED, 1u << 30);
                    BOOST_TEST(run_delay(ioc));
                    BOOST_TEST(f.fired());
                    BOOST_TEST_EQ(threads.count(), 1u);
                },
                16, 8);
        };
        thread_serves(sys::GetProcAddress);
        // The waitable timer exists when the packet is refused, and the
        // packet too when attaching it is; both are closed.
        thread_serves(sys::NtCreateWaitCompletionPacket);
        thread_serves(sys::NtAssociateWaitCompletionPacket);
    }

    // Delivery detaches the wait packet. A failure to attach it again
    // is thrown, and must not lose the timers: the next run tries again
    // instead of waiting for a packet that never comes.
    void testTimerPacketAttachFails()
    {
        if (!hook_is_live(sys::NtAssociateWaitCompletionPacket))
        {
            skip_dead_hook("NtAssociateWaitCompletionPacket");
            return;
        }
        io_context ioc(iocp);
        bool done = false;
        auto body = [&]() -> capy::task<> {
            auto [ec] = co_await corosio::delay(std::chrono::milliseconds(1));
            done      = !ec;
        };
        capy::run_async(ioc.get_executor())(body());
        {
            // The first attach is the one the timers start with. The
            // hook fails with a status the library turns into
            // ERROR_GEN_FAILURE; the arm's error goes unread.
            fault_scope f(
                sys::NtAssociateWaitCompletionPacket, ERROR_GEN_FAILURE, 2);
            expect_system_error([&] { ioc.run(); }, win_err(ERROR_GEN_FAILURE));
            BOOST_TEST(f.fired());
        }
        ioc.restart();
        BOOST_TEST(run_delay(ioc));
        BOOST_TEST(done);
    }

    void testTimerThreadWaitFails()
    {
        // The wait is the first thing the timer thread does, but the
        // thread starts asynchronously: destroying the context right
        // away can set the shutdown flag before the loop is entered
        // and the wait never happens.
        // So the context is held until the arm reports, bounded so a
        // wait that never comes fails rather than hangs.
        //
        // WaitForSingleObject is not ours alone: the CRT and the
        // standard library reach it through the same import thunk --
        // std::thread::join at the end of this scope certainly does,
        // and a first-use initialization anywhere might. Any of those
        // would spend the process-wide arm on the caller and leave
        // this test passing without the timer thread ever having been
        // faulted. A thread-local arm shadows the process-wide one for
        // the thread that holds it, and an arm whose nth is out of
        // reach never fires, so `shield` turns every wait on this
        // thread into a plain forward and leaves the process-wide arm
        // for the timer thread, the only other one this context
        // starts: the blocking-I/O pool holds no worker until
        // something posts blocking work, and this test posts none.
        fault_scope shield(
            sys::WaitForSingleObject, ERROR_INVALID_HANDLE,
            (std::numeric_limits<unsigned>::max)());
        fault_scope f(
            sys::WaitForSingleObject, ERROR_INVALID_HANDLE, 1, any_thread);
        {
            io_context ioc(iocp);
            // The first timer starts the timer thread on an ntdll
            // without the wait packet.
            fault_scope no_packet(sys::GetProcAddress, ERROR_PROC_NOT_FOUND);
            corosio::detail::timer t(ioc);
            for (int i = 0; i < 2000 && !f.fired(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        BOOST_TEST(f.fired());
        BOOST_TEST(!shield.fired());
    }

    void testStopPostFails()
    {
        io_context ioc(iocp);
        // The shutdown packet is the only thing that wakes a blocked
        // run(), so a failed post is reported rather than ignored.
        fault_scope f(
            sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
        expect_system_error(
            [&] { ioc.stop(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        BOOST_TEST(f.fired());
    }

    void testStopPostZeroLastErrorReported()
    {
        io_context ioc(iocp);
        // A failed post that leaves no last error still failed.
        fault_scope f(sys::PostQueuedCompletionStatus, 0);
        expect_system_error(
            [&] { ioc.stop(); }, win_err(ERROR_INVALID_PARAMETER));
        BOOST_TEST(f.fired());
    }

    void testStopPostFailureRetriedByRun()
    {
        io_context ioc(iocp);
        bool fired = false;
        auto body  = [&]() -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::seconds(5));
            fired       = true;
        };
        capy::run_async(ioc.get_executor())(body());
        {
            fault_scope f(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            expect_system_error(
                [&] { ioc.stop(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        }
        // The stopped context still has work, so run() must retry the
        // lost wakeup instead of waiting for the timer.
        ioc.run();
        BOOST_TEST(!fired);
        BOOST_TEST(ioc.stopped());
    }

    void testStopPostRetryFailureRecorded()
    {
        io_context ioc(iocp);
        bool fired = false;
        auto body  = [&]() -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::seconds(5));
            fired       = true;
        };
        capy::run_async(ioc.get_executor())(body());
        {
            // The stop and run()'s retry of it both fail.
            fault_scope first(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            fault_scope retry(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            expect_system_error(
                [&] { ioc.stop(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
            expect_system_error(
                [&] { ioc.run(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
            BOOST_TEST(retry.fired());
        }
        // The failed retry must stay recorded, or this run() waits for
        // the timer instead of retrying the wakeup again.
        ioc.run();
        BOOST_TEST(!fired);
        BOOST_TEST(ioc.stopped());
    }

    void testStopPostRetried()
    {
        io_context ioc(iocp);
        {
            fault_scope f(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            expect_system_error(
                [&] { ioc.stop(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        }
        // Already stopped, but no wakeup was queued, so a second stop
        // must try the post again.
        fault_scope f(
            sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
        expect_system_error(
            [&] { ioc.stop(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        BOOST_TEST(f.fired());
    }

    void testPostFallbackRuns()
    {
        io_context ioc(iocp);
        bool ran   = false;
        bool fired = false;
        auto body  = [&]() -> capy::task<> {
            {
                // A failed post falls back to the allocating handle
                // path, so the work still runs.
                fault_scope f(
                    sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
                co_await post_awaitable{};
                fired = f.fired();
            }
            ran = true;
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(fired);
        BOOST_TEST(ran);
    }

    void testRunLoopDequeueFails()
    {
        io_context ioc(iocp);
        // A dequeue that reports failure with no OVERLAPPED is not a
        // timeout, so the run loop throws.
        fault_scope f(sys::GetQueuedCompletionStatus, ERROR_INVALID_HANDLE);
        auto body = [&]() -> capy::task<> {
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(1));
        };
        capy::run_async(ioc.get_executor())(body());
        expect_system_error([&] { ioc.run(); }, win_err(ERROR_INVALID_HANDLE));
        BOOST_TEST(f.fired());
    }

    void testWorkFinishedStopPostRetried()
    {
        io_context ioc(iocp);
        // The last handler's completion stops the context from inside
        // a noexcept path; run() retries the lost wakeup, and a retry
        // that succeeds leaves nothing to report.
        std::optional<fault_scope> f;
        auto body = [&]() -> capy::task<> {
            f.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            co_return;
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(f && f->fired());
        BOOST_TEST(ioc.stopped());
    }

    void testWorkFinishedStopPostFails()
    {
        io_context ioc(iocp);
        // The self-stop's post and run()'s own stop both fail, so the
        // failure reaches run()'s caller.
        std::optional<fault_scope> first;
        std::optional<fault_scope> retry;
        auto body = [&]() -> capy::task<> {
            first.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            retry.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            co_return;
        };
        capy::run_async(ioc.get_executor())(body());
        expect_system_error(
            [&] { ioc.run(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        BOOST_TEST(first && first->fired());
        BOOST_TEST(retry && retry->fired());
        BOOST_TEST(ioc.stopped());
    }

    void testRunOneStopPostRetried()
    {
        io_context ioc(iocp);
        // run_one() has no stop of its own after the handler, so the
        // recorded failure is what retries the wakeup.
        std::optional<fault_scope> f;
        auto body = [&]() -> capy::task<> {
            f.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            co_return;
        };
        capy::run_async(ioc.get_executor())(body());
        BOOST_TEST_EQ(ioc.run_one(), 1u);
        BOOST_TEST(f && f->fired());
        BOOST_TEST(ioc.stopped());
    }

    void testRunOneStopPostFails()
    {
        io_context ioc(iocp);
        std::optional<fault_scope> first;
        std::optional<fault_scope> retry;
        auto body = [&]() -> capy::task<> {
            first.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            retry.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            co_return;
        };
        capy::run_async(ioc.get_executor())(body());
        expect_system_error(
            [&] { ioc.run_one(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        BOOST_TEST(first && first->fired());
        BOOST_TEST(retry && retry->fired());
        BOOST_TEST(ioc.stopped());
    }

    void testPollOneStopPostFails()
    {
        io_context ioc(iocp);
        // poll_one() reports the failure the same way when its retry
        // fails too.
        std::optional<fault_scope> first;
        std::optional<fault_scope> retry;
        auto body = [&]() -> capy::task<> {
            first.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            retry.emplace(
                sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
            co_return;
        };
        capy::run_async(ioc.get_executor())(body());
        expect_system_error(
            [&] { ioc.poll_one(); }, win_err(ERROR_NO_SYSTEM_RESOURCES));
        BOOST_TEST(first && first->fired());
        BOOST_TEST(retry && retry->fired());
        BOOST_TEST(ioc.stopped());
    }

    void testTcpOpenFails()
    {
        io_context ioc(iocp);
        {
            tcp_socket s(ioc);
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::address_family_not_supported);
            BOOST_TEST(!s.is_open());
        }
        // The socket exists when the association fails, so the
        // failure path owns closing it.
        expect_no_handle_leak([&] {
            tcp_socket s(ioc);
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            auto ec = s.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(!s.is_open());
        });
    }

    void testTcpAssignFails()
    {
        io_context ioc(iocp);
        auto h = make_native_socket(AF_INET, SOCK_STREAM);
        make_native_adoptable(h);
        expect_no_handle_leak([&] {
            {
                // SO_PROTOCOL_INFOW is how adoption learns the
                // family and type.
                tcp_socket s(ioc);
                fault_scope f(sys::getsockopt, WSAENOTSOCK);
                auto ec = s.assign(h);
                BOOST_TEST(f.fired());
                BOOST_TEST(ec == std::errc::not_a_socket);
                BOOST_TEST(!s.is_open());
            }
            {
                tcp_socket s(ioc);
                fault_scope f(
                    sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                auto ec = s.assign(h);
                BOOST_TEST(f.fired());
                BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
                BOOST_TEST(!s.is_open());
            }
        });
        // A rejected adoption leaves the socket with the caller.
        BOOST_TEST(native_socket_valid(h));
        close_native_socket(h);
    }

    void testTcpBindFails()
    {
        io_context ioc(iocp);
        tcp_socket s(ioc);
        BOOST_TEST(!s.open(family::v4));
        fault_scope f(sys::bind, WSAEADDRINUSE);
        auto ec = s.bind(loopback());
        BOOST_TEST(f.fired());
        BOOST_TEST(ec == std::errc::address_in_use);
        BOOST_TEST(s.is_open());
    }

    void testTcpOptionsFail()
    {
        io_context ioc(iocp);
        tcp_socket s(ioc);
        BOOST_TEST(!s.open(family::v4));
        {
            fault_scope f(sys::setsockopt, WSAENOTSOCK);
            BOOST_TEST(
                s.set_option(socket_option::reuse_address(true)) ==
                std::errc::not_a_socket);
            BOOST_TEST(f.fired());
            BOOST_TEST(s.is_open());
        }
        {
            fault_scope f(sys::getsockopt, WSAENOTSOCK);
            auto [gec, gopt] = s.get_option<socket_option::reuse_address>();
            BOOST_TEST(gec == std::errc::not_a_socket);
            BOOST_TEST(!gopt.value());
            BOOST_TEST(f.fired());
            BOOST_TEST(s.is_open());
        }
        {
            fault_scope f(sys::shutdown, WSAENOTSOCK);
            BOOST_TEST(
                s.shutdown(tcp_socket::shutdown_both) ==
                std::errc::not_a_socket);
            BOOST_TEST(f.fired());
        }
    }

    void testTcpReleaseIgnoresDissociate()
    {
        if (!hook_is_live(sys::NtSetInformationFile))
        {
            skip_dead_hook("NtSetInformationFile");
            return;
        }
        io_context ioc(iocp);
        tcp_socket s(ioc);
        BOOST_TEST(!s.open(family::v4));
        // Severing the port association is best effort: the caller
        // gets a working socket either way.
        fault_scope f(sys::NtSetInformationFile, ERROR_INVALID_PARAMETER);
        auto [rel_ec, h] = s.release();
        BOOST_TEST(!rel_ec);
        BOOST_TEST(f.fired());
        BOOST_TEST(!s.is_open());
        BOOST_TEST(native_socket_valid(h));
        close_native_socket(h);
    }

    void testTcpExtensionPointerMissing()
    {
        // load_extension_functions runs once, from the tcp service's
        // constructor, which runs when the first tcp object is
        // created, so the arm has to precede the acceptor.
        fault_scope f(sys::WSAIoctl, WSAEOPNOTSUPP);
        io_context ioc(iocp);

        tcp_acceptor acc(ioc, loopback());
        BOOST_TEST(f.fired());
        auto port = acc.local_endpoint().port();
        tcp_socket s(ioc);
        BOOST_TEST(!s.open(family::v4));
        std::error_code cec;
        auto body = [&]() -> capy::task<> {
            auto [ec] =
                co_await s.connect(endpoint(ipv4_address::loopback(), port));
            cec = ec;
        };
        capy::run_async(ioc.get_executor())(body());
        ioc.run();
        BOOST_TEST(cec == std::errc::operation_not_supported);
    }

    void testTcpConnectFails()
    {
        io_context ioc(iocp);
        tcp_acceptor acc(ioc, loopback());
        auto const ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());
        std::error_code bec, sec, cec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                // ConnectEx needs a bound socket, so an unbound one
                // is bound to the wildcard first.
                tcp_socket s(ioc);
                BOOST_TEST(!s.open(family::v4));
                fault_scope f(sys::bind, WSAEADDRNOTAVAIL);
                auto [ec] = co_await s.connect(ep);
                bec       = ec;
                BOOST_TEST(f.fired());
            }
            if (hook_is_live(sys::ConnectEx))
            {
                tcp_socket s(ioc);
                BOOST_TEST(!s.open(family::v4));
                fault_scope f(sys::ConnectEx, WSAECONNREFUSED);
                auto [ec] = co_await s.connect(ep);
                sec       = ec;
                BOOST_TEST(f.fired());
            }
            else
            {
                skip_dead_hook("ConnectEx");
            }
            {
                // The kernel result of a queued connect only exists
                // on the completion.
                tcp_socket s(ioc);
                BOOST_TEST(!s.open(family::v4));
                completion_fault_scope q(ERROR_CONNECTION_REFUSED);
                auto [ec] = co_await s.connect(ep);
                cec       = ec;
                BOOST_TEST(q.fired());
            }
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(bec == std::errc::address_not_available);
        if (hook_is_live(sys::ConnectEx))
            BOOST_TEST(sec == std::errc::connection_refused);
        BOOST_TEST(cec == std::errc::connection_refused);
    }

    void testTcpReadWriteFails()
    {
        io_context ioc(iocp);
        auto [a, b] = must(make_socket_pair(ioc));
        char buf[8] = {};
        char out[4] = "abc";
        std::error_code rec, wec, rcec, wcec, eec;
        std::size_t en = 99;
        bool expired   = false;
        auto body      = [&]() -> capy::task<> {
            {
                fault_scope f(sys::WSARecv, WSAENOTSOCK);
                auto [ec, n] = co_await a.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rec         = ec;
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::WSASend, WSAENOTSOCK);
                auto [ec, n] =
                    co_await a.write_some(capy::const_buffer(out, 3));
                std::ignore = n;
                wec         = ec;
                BOOST_TEST(f.fired());
            }
            {
                auto [ec, n] =
                    co_await b.write_some(capy::const_buffer(out, 3));
                std::ignore = n;
                BOOST_TEST(!ec);
            }
            {
                // A remote reset reaches a pending read as
                // ERROR_NETNAME_DELETED, which off the accept path
                // means connection_reset.
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] = co_await a.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rcec        = ec;
                BOOST_TEST(q.fired());
            }
            {
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] =
                    co_await a.write_some(capy::const_buffer(out, 3));
                std::ignore = n;
                wcec        = ec;
                BOOST_TEST(q.fired());
            }
            {
                auto [ec, n] =
                    co_await b.write_some(capy::const_buffer(out, 3));
                std::ignore = n;
                BOOST_TEST(!ec);
            }
            {
                // A receive shortened to nothing completes with zero
                // bytes even with data waiting, which the stream
                // contract reads as end of file.
                auto f       = fault_scope::returning(sys::WSARecv, 0);
                auto [ec, n] = co_await a.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                eec = ec;
                en  = n;
                BOOST_TEST(f.fired());
            }
            a.cancel();
            b.cancel();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(rec == std::errc::not_a_socket);
        BOOST_TEST(wec == std::errc::not_a_socket);
        BOOST_TEST(rcec == std::errc::connection_reset);
        BOOST_TEST(wcec == std::errc::connection_reset);
        BOOST_TEST(eec == capy::error::eof);
        BOOST_TEST_EQ(en, 0u);
    }

    void testAcceptorOpenFails()
    {
        io_context ioc(iocp);
        {
            tcp_acceptor acc(ioc);
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::address_family_not_supported);
            BOOST_TEST(!acc.is_open());
        }
        expect_no_handle_leak([&] {
            tcp_acceptor acc(ioc);
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(!acc.is_open());
        });
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            fault_scope f(sys::bind, WSAEADDRINUSE);
            BOOST_TEST(acc.bind(loopback()) == std::errc::address_in_use);
            BOOST_TEST(f.fired());
        }
        {
            tcp_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            BOOST_TEST(!acc.bind(loopback()));
            fault_scope f(sys::listen, WSAEOPNOTSUPP);
            BOOST_TEST(acc.listen() == std::errc::operation_not_supported);
            BOOST_TEST(f.fired());
        }
        {
            // The convenience constructor reports the same codes by
            // throwing, once per leg it walks.
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            expect_system_error(
                [&] { tcp_acceptor acc(ioc, loopback()); },
                std::errc::address_family_not_supported);
            BOOST_TEST(f.fired());
        }
        {
            fault_scope f(sys::listen, WSAEOPNOTSUPP);
            expect_system_error(
                [&] { tcp_acceptor acc(ioc, loopback()); },
                std::errc::operation_not_supported);
            BOOST_TEST(f.fired());
        }
    }

    void testAcceptFails()
    {
        io_context ioc(iocp);
        tcp_acceptor acc(ioc, loopback());
        auto const ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());
        std::error_code sockec, portec, syncec, compec, waitec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            tcp_socket server(ioc);
            {
                // Writability carries no meaning for a listening
                // socket and reaches no syscall.
                auto [ec] = co_await acc.wait(wait_type::write);
                waitec    = ec;
            }
            {
                tcp_socket client(ioc);
                auto [cec] = co_await client.connect(ep);
                BOOST_TEST(!cec);
                fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
                auto [ec] = co_await acc.accept(server);
                sockec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!server.is_open());
                client.cancel();
                client.close();
            }
            {
                tcp_socket client(ioc);
                auto [cec] = co_await client.connect(ep);
                BOOST_TEST(!cec);
                // No handle-count assertion here: the client socket
                // this accept needs is created inside the same window,
                // so the count carries more than the accept's own
                // bookkeeping.
                fault_scope f(
                    sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                auto [ec] = co_await acc.accept(server);
                portec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!server.is_open());
                client.cancel();
                client.close();
            }
            if (hook_is_live(sys::AcceptEx))
            {
                tcp_socket client(ioc);
                auto [cec] = co_await client.connect(ep);
                BOOST_TEST(!cec);
                fault_scope f(sys::AcceptEx, WSAENOTSOCK);
                auto [ec] = co_await acc.accept(server);
                syncec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!server.is_open());
                client.cancel();
                client.close();
            }
            else
            {
                skip_dead_hook("AcceptEx");
            }
            {
                tcp_socket client(ioc);
                auto [cec] = co_await client.connect(ep);
                BOOST_TEST(!cec);
                // On the accept path ERROR_NETNAME_DELETED means the
                // half-open connection died, not a reset stream.
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec] = co_await acc.accept(server);
                compec    = ec;
                BOOST_TEST(q.fired());
                BOOST_TEST(!server.is_open());
                client.cancel();
                client.close();
            }
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(waitec == std::errc::operation_not_supported);
        BOOST_TEST(sockec == std::errc::address_family_not_supported);
        BOOST_TEST(portec == win_err(ERROR_INVALID_PARAMETER));
        if (hook_is_live(sys::AcceptEx))
            BOOST_TEST(syncec == std::errc::not_a_socket);
        BOOST_TEST(compec == std::errc::connection_aborted);
    }

    // An accept reads both endpoints out of the buffer AcceptEx filled,
    // so it asks the kernel for neither.
    void testAcceptReadsAcceptExAddresses()
    {
        if (!hook_is_live(sys::getsockname) || !hook_is_live(sys::getpeername))
        {
            skip_dead_hook("getsockname/getpeername");
            return;
        }
        io_context ioc(iocp);
        tcp_acceptor acc(ioc, loopback());
        auto const ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());
        tcp_socket client(ioc);
        tcp_socket server(ioc);
        std::error_code cec, aec;
        unsigned names = 1, peers = 1;
        endpoint client_local, local, remote;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            // The connection waits in the backlog, so the counted window
            // holds the accept alone.
            auto [ec]    = co_await client.connect(ep);
            cec          = ec;
            client_local = client.local_endpoint();
            // Count this thread's calls; the ones they would fail are
            // never reached.
            fault_scope n(sys::getsockname, WSAEFAULT, 1u << 30);
            fault_scope p(sys::getpeername, WSAEFAULT, 1u << 30);
            auto [aec2] = co_await acc.accept(server);
            aec         = aec2;
            names       = n.count();
            peers       = p.count();
            local       = server.local_endpoint();
            remote      = server.remote_endpoint();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(!cec);
        BOOST_TEST(!aec);
        BOOST_TEST_EQ(names, 0u);
        BOOST_TEST_EQ(peers, 0u);
        BOOST_TEST(local == ep);
        BOOST_TEST(remote == client_local);
        BOOST_TEST(remote.port() != 0);
    }

    // A provider that hands out AcceptEx without GetAcceptExSockaddrs
    // still has its accepts served: the endpoints then come from the
    // kernel, one getsockname and one getpeername.
    void testAcceptWithoutGetAcceptExSockaddrs()
    {
        if (!hook_is_live(sys::getsockname) || !hook_is_live(sys::getpeername))
        {
            skip_dead_hook("getsockname/getpeername");
            return;
        }
        // The tcp service looks up ConnectEx, AcceptEx and then
        // GetAcceptExSockaddrs when the first tcp object is created, so
        // the arm precedes the acceptor and fails the third lookup.
        fault_scope f(sys::WSAIoctl, WSAEOPNOTSUPP, 3);
        io_context ioc(iocp);
        tcp_acceptor acc(ioc, loopback());
        BOOST_TEST(f.fired());
        auto const ep =
            endpoint(ipv4_address::loopback(), acc.local_endpoint().port());
        tcp_socket client(ioc);
        tcp_socket server(ioc);
        std::error_code cec, aec;
        unsigned names = 0, peers = 0;
        endpoint client_local, local, remote;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            auto [ec]    = co_await client.connect(ep);
            cec          = ec;
            client_local = client.local_endpoint();
            // Count this thread's calls; the ones they would fail are
            // never reached.
            fault_scope n(sys::getsockname, WSAEFAULT, 1u << 30);
            fault_scope p(sys::getpeername, WSAEFAULT, 1u << 30);
            auto [aec2] = co_await acc.accept(server);
            aec         = aec2;
            names       = n.count();
            peers       = p.count();
            local       = server.local_endpoint();
            remote      = server.remote_endpoint();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(!cec);
        BOOST_TEST(!aec);
        BOOST_TEST_EQ(names, 1u);
        BOOST_TEST_EQ(peers, 1u);
        BOOST_TEST(local == ep);
        BOOST_TEST(remote == client_local);
        BOOST_TEST(remote.port() != 0);
    }

    void testUdpSetupFails()
    {
        io_context ioc(iocp);
        {
            udp_socket u(ioc);
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            auto ec = u.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::address_family_not_supported);
            BOOST_TEST(!u.is_open());
        }
        expect_no_handle_leak([&] {
            udp_socket u(ioc);
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            auto ec = u.open(family::v4);
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(!u.is_open());
        });
        {
            udp_socket u(ioc);
            BOOST_TEST(!u.open(family::v4));
            fault_scope f(sys::bind, WSAEADDRINUSE);
            BOOST_TEST(u.bind(loopback()) == std::errc::address_in_use);
            BOOST_TEST(f.fired());
            BOOST_TEST(u.is_open());
        }
        {
            auto h = make_native_socket(AF_INET, SOCK_DGRAM);
            make_native_adoptable(h);
            expect_no_handle_leak([&] {
                {
                    udp_socket u(ioc);
                    fault_scope f(sys::getsockopt, WSAENOTSOCK);
                    BOOST_TEST(u.assign(h) == std::errc::not_a_socket);
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!u.is_open());
                }
                {
                    udp_socket u(ioc);
                    fault_scope f(
                        sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                    BOOST_TEST(u.assign(h) == win_err(ERROR_INVALID_PARAMETER));
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!u.is_open());
                }
            });
            BOOST_TEST(native_socket_valid(h));
            close_native_socket(h);
        }
        {
            udp_socket u(ioc);
            BOOST_TEST(!u.open(family::v4));
            {
                fault_scope f(sys::setsockopt, WSAENOTSOCK);
                BOOST_TEST(
                    u.set_option(socket_option::reuse_address(true)) ==
                    std::errc::not_a_socket);
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::getsockopt, WSAENOTSOCK);
                auto [gec, gopt] = u.get_option<socket_option::reuse_address>();
                BOOST_TEST(gec == std::errc::not_a_socket);
                BOOST_TEST(!gopt.value());
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::shutdown, WSAENOTSOCK);
                BOOST_TEST(
                    u.shutdown(udp_socket::shutdown_both) ==
                    std::errc::not_a_socket);
                BOOST_TEST(f.fired());
            }
        }
    }

    void testUdpIoFails()
    {
        io_context ioc(iocp);
        udp_socket a(ioc), b(ioc);
        BOOST_TEST(!a.open(family::v4));
        BOOST_TEST(!a.bind(loopback()));
        BOOST_TEST(!b.open(family::v4));
        BOOST_TEST(!b.bind(loopback()));
        auto const a_ep =
            endpoint(ipv4_address::loopback(), a.local_endpoint().port());
        auto const b_ep =
            endpoint(ipv4_address::loopback(), b.local_endpoint().port());
        char buf[8] = {};
        char out[4] = "abc";
        std::error_code stec, rfec, stcec, rfcec, conec, sec, rec, scec, rcec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                fault_scope f(sys::WSASendTo, WSAENOTSOCK);
                auto [ec, n] =
                    co_await a.send_to(capy::const_buffer(out, 3), b_ep);
                std::ignore = n;
                stec        = ec;
                BOOST_TEST(f.fired());
            }
            {
                endpoint src;
                fault_scope f(sys::WSARecvFrom, WSAENOTSOCK);
                auto [ec, n] = co_await b.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), src);
                std::ignore = n;
                rfec        = ec;
                BOOST_TEST(f.fired());
            }
            {
                // The kernel result of a queued WSASendTo only exists
                // on the completion, so the unconnected send has its
                // own completion fault.
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] =
                    co_await a.send_to(capy::const_buffer(out, 3), b_ep);
                std::ignore = n;
                stcec       = ec;
                BOOST_TEST(q.fired());
            }
            {
                // That datagram really went out — only its completion
                // was rewritten — so the receive has a real one to
                // fail in turn.
                endpoint src;
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] = co_await b.recv_from(
                    capy::mutable_buffer(buf, sizeof(buf)), src);
                std::ignore = n;
                rfcec       = ec;
                BOOST_TEST(q.fired());
            }
            {
                // A datagram connect is synchronous: WSAConnect
                // either names the peer or reports why not.
                fault_scope f(sys::WSAConnect, WSAEAFNOSUPPORT);
                auto [ec] = co_await a.connect(b_ep);
                conec     = ec;
                BOOST_TEST(f.fired());
            }
            {
                auto [ec] = co_await a.connect(b_ep);
                BOOST_TEST(!ec);
            }
            {
                auto [ec] = co_await b.connect(a_ep);
                BOOST_TEST(!ec);
            }
            {
                fault_scope f(sys::WSASend, WSAENOTSOCK);
                auto [ec, n] = co_await a.send(capy::const_buffer(out, 3));
                std::ignore  = n;
                sec          = ec;
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::WSARecv, WSAENOTSOCK);
                auto [ec, n] =
                    co_await b.recv(capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rec         = ec;
                BOOST_TEST(f.fired());
            }
            {
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] = co_await a.send(capy::const_buffer(out, 3));
                std::ignore  = n;
                scec         = ec;
                BOOST_TEST(q.fired());
            }
            {
                // The datagram sent above is already queued, so the
                // receive has a real completion to fail.
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec, n] =
                    co_await b.recv(capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rcec        = ec;
                BOOST_TEST(q.fired());
            }
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        // A receive parks until its datagram lands; the guard turns a
        // dropped one into a failure instead of a stalled run loop.
        BOOST_TEST(!expired);
        BOOST_TEST(stec == std::errc::not_a_socket);
        BOOST_TEST(rfec == std::errc::not_a_socket);
        BOOST_TEST(stcec == std::errc::connection_reset);
        BOOST_TEST(rfcec == std::errc::connection_reset);
        BOOST_TEST(conec == std::errc::address_family_not_supported);
        BOOST_TEST(sec == std::errc::not_a_socket);
        BOOST_TEST(rec == std::errc::not_a_socket);
        BOOST_TEST(scec == std::errc::connection_reset);
        BOOST_TEST(rcec == std::errc::connection_reset);
    }

    void testLocalSetupFails()
    {
        io_context ioc(iocp);
        {
            local_stream_socket s(ioc);
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            auto ec = s.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::address_family_not_supported);
            BOOST_TEST(!s.is_open());
        }
        expect_no_handle_leak([&] {
            local_stream_socket s(ioc);
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            auto ec = s.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(!s.is_open());
        });
        {
            local_stream_acceptor acc(ioc);
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == std::errc::address_family_not_supported);
            BOOST_TEST(!acc.is_open());
        }
        expect_no_handle_leak([&] {
            local_stream_acceptor acc(ioc);
            fault_scope f(sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
            auto ec = acc.open();
            BOOST_TEST(f.fired());
            BOOST_TEST(ec == win_err(ERROR_INVALID_PARAMETER));
            BOOST_TEST(!acc.is_open());
        });
        {
            auto h = make_native_socket(AF_UNIX, SOCK_STREAM);
            make_native_adoptable(h);
            expect_no_handle_leak([&] {
                {
                    // Adoption learns the family and type from
                    // SO_PROTOCOL_INFOW here too.
                    local_stream_socket s(ioc);
                    fault_scope f(sys::getsockopt, WSAENOTSOCK);
                    BOOST_TEST(s.assign(h) == std::errc::not_a_socket);
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!s.is_open());
                }
                {
                    local_stream_socket s(ioc);
                    fault_scope f(
                        sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                    BOOST_TEST(s.assign(h) == win_err(ERROR_INVALID_PARAMETER));
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!s.is_open());
                }
            });
            // A rejected adoption leaves the socket with the caller.
            BOOST_TEST(native_socket_valid(h));
            close_native_socket(h);
        }
        temp_socket_dir dir;
        auto const ep = test::must(corosio::make_local_endpoint(dir.path()));
        {
            // With no file at the path there is nothing to delete.
            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            fault_scope f(sys::DeleteFileA, ERROR_ACCESS_DENIED);
            BOOST_TEST(!acc.bind(ep, bind_option::unlink_existing));
            BOOST_TEST(!f.fired());
            BOOST_TEST(acc.is_open());
        }
        {
            // The socket file left behind is removed best effort; when
            // the delete fails the bind reports the path in use.
            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            fault_scope f(sys::DeleteFileA, ERROR_ACCESS_DENIED);
            BOOST_TEST(
                acc.bind(ep, bind_option::unlink_existing) ==
                std::errc::address_in_use);
            BOOST_TEST(f.fired());
        }
        {
            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            fault_scope f(sys::bind, WSAEADDRINUSE);
            BOOST_TEST(acc.bind(ep) == std::errc::address_in_use);
            BOOST_TEST(f.fired());
            BOOST_TEST(acc.is_open());
        }
        {
            local_stream_acceptor acc(ioc);
            BOOST_TEST(!acc.open());
            BOOST_TEST(!acc.bind(ep, bind_option::unlink_existing));
            fault_scope f(sys::listen, WSAEOPNOTSUPP);
            BOOST_TEST(acc.listen() == std::errc::operation_not_supported);
            BOOST_TEST(f.fired());
            // Not latched: the acceptor is still bound and open, so a
            // second listen takes.
            BOOST_TEST(acc.is_open());
            BOOST_TEST(!acc.listen());
        }
        // The convenience constructor walks open, bind and listen and
        // throws at whichever fails. Its bind does not unlink, so the
        // open leg -- which never reaches it -- and the listen leg --
        // which leaves the path bound -- each get a path of their own.
        {
            temp_socket_dir odir;
            fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
            expect_system_error(
                [&] {
                    local_stream_acceptor a(
                        ioc,
                        test::must(corosio::make_local_endpoint(odir.path())));
                },
                std::errc::address_family_not_supported);
            BOOST_TEST(f.fired());
        }
        {
            temp_socket_dir ldir;
            fault_scope f(sys::listen, WSAEOPNOTSUPP);
            expect_system_error(
                [&] {
                    local_stream_acceptor a(
                        ioc,
                        test::must(corosio::make_local_endpoint(ldir.path())));
                },
                std::errc::operation_not_supported);
            BOOST_TEST(f.fired());
        }
    }

    void testLocalConnectAcceptFails()
    {
        io_context ioc(iocp);
        temp_socket_dir dir;
        auto const ep = test::must(corosio::make_local_endpoint(dir.path()));
        local_stream_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(ep, bind_option::unlink_existing));
        BOOST_TEST(!acc.listen());
        std::error_code bec, sockec, portec, syncec, compec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                // AF_UNIX ConnectEx also needs a bound socket, which
                // it satisfies with a family-only sockaddr_un.
                local_stream_socket s(ioc);
                BOOST_TEST(!s.open());
                fault_scope f(sys::bind, WSAEADDRNOTAVAIL);
                auto [ec] = co_await s.connect(ep);
                bec       = ec;
                BOOST_TEST(f.fired());
            }
            local_stream_socket peer(ioc);
            {
                local_stream_socket c(ioc);
                BOOST_TEST(!c.open());
                auto [cec] = co_await c.connect(ep);
                BOOST_TEST(!cec);
                fault_scope f(sys::WSASocketW, WSAEAFNOSUPPORT);
                auto [ec] = co_await acc.accept(peer);
                sockec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!peer.is_open());
                c.cancel();
                c.close();
            }
            {
                local_stream_socket c(ioc);
                BOOST_TEST(!c.open());
                auto [cec] = co_await c.connect(ep);
                BOOST_TEST(!cec);
                fault_scope f(
                    sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                auto [ec] = co_await acc.accept(peer);
                portec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!peer.is_open());
                c.cancel();
                c.close();
            }
            if (hook_is_live(sys::AcceptEx))
            {
                // The AF_UNIX accept reaches the same substituted
                // pointer as the tcp one.
                local_stream_socket c(ioc);
                BOOST_TEST(!c.open());
                auto [cec] = co_await c.connect(ep);
                BOOST_TEST(!cec);
                fault_scope f(sys::AcceptEx, WSAENOTSOCK);
                auto [ec] = co_await acc.accept(peer);
                syncec    = ec;
                BOOST_TEST(f.fired());
                BOOST_TEST(!peer.is_open());
                c.cancel();
                c.close();
            }
            else
            {
                skip_dead_hook("AcceptEx");
            }
            {
                local_stream_socket c(ioc);
                BOOST_TEST(!c.open());
                auto [cec] = co_await c.connect(ep);
                BOOST_TEST(!cec);
                completion_fault_scope q(ERROR_NETNAME_DELETED);
                auto [ec] = co_await acc.accept(peer);
                compec    = ec;
                BOOST_TEST(q.fired());
                BOOST_TEST(!peer.is_open());
                c.cancel();
                c.close();
            }
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(bec == std::errc::address_not_available);
        BOOST_TEST(sockec == std::errc::address_family_not_supported);
        BOOST_TEST(portec == win_err(ERROR_INVALID_PARAMETER));
        if (hook_is_live(sys::AcceptEx))
            BOOST_TEST(syncec == std::errc::not_a_socket);
        BOOST_TEST(compec == std::errc::connection_aborted);
    }

    /* The deferred queue, and a re-post that puts an op back on it.

       A post that fails leaves the work on completed_ops_ with
       dispatch_required_ raised, and do_one consults that flag only at
       the top of its loop. The failure inside the drain therefore
       raises it again just after the check, leaving the loop blocked
       in GetQueuedCompletionStatus with work waiting: a timer is what
       brings it round, and the wake is posted by the timer thread,
       whose calls no arm here counts.
    */
    void testPostDeferredFallbackRuns()
    {
        io_context ioc(iocp);
        bool ran     = false;
        bool fired   = false;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                // 1 is the continuation post, 2 the allocating handle
                // post it falls back to -- the one that reaches the
                // deferred queue -- and 3 the drain's own re-post.
                fault_scope f1(
                    sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES,
                    1);
                fault_scope f2(
                    sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES,
                    2);
                fault_scope f3(
                    sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES,
                    3);
                co_await post_awaitable{};
                fired = f1.fired() && f2.fired() && f3.fired();
            }
            ran = true;
            ioc.stop();
        };
        auto pump = [&]() -> capy::task<> {
            while (!ran)
            {
                std::ignore =
                    co_await corosio::delay(std::chrono::milliseconds(5));
            }
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(pump());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(fired);
        BOOST_TEST(ran);
    }

    /* An inline completion whose own post fails.

       A synchronous failure is published through on_completion, which
       posts a key_result_stored packet to carry it. Landing on the
       deferred queue instead is the only fallback that path has, and
       the run loop's next turn is what dispatches it -- the flag is
       raised while the loop is still inside the packet that resumed
       this coroutine, so it is seen on the way back round.
    */
    void testInlineCompletionPostFails()
    {
        io_context ioc(iocp);
        auto [a, b] = must(make_socket_pair(ioc));
        char buf[8] = {};
        std::error_code rec;
        bool fired   = false;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                fault_scope r(sys::WSARecv, WSAENOTSOCK);
                fault_scope p(
                    sys::PostQueuedCompletionStatus, ERROR_NO_SYSTEM_RESOURCES);
                auto [ec, n] = co_await a.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rec         = ec;
                fired       = r.fired() && p.fired();
            }
            a.cancel();
            b.cancel();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(fired);
        BOOST_TEST(rec == std::errc::not_a_socket);
    }

    /* What a wait needs from the system and does not get costs that
       wait alone.

       A poll request names the socket by its base handle, which a
       layered provider may keep to itself. It goes out on a helper
       handle, which a socket's first wait opens and binds to the port
       when no group has room, and the driver may refuse the request.
       No packet comes after any of these: the wait completes with the
       refusal, and the next one asks again.
    */
    void testWaitRefusedBySystem()
    {
        if (!hook_is_live(sys::NtCreateFile))
        {
            skip_dead_hook("NtCreateFile");
            return;
        }
        // The two NT calls answer with a status, which the poller
        // turns into ERROR_GEN_FAILURE; their arm's error goes unread.
        // So does the lookup's, unless it says the handle is no socket.
        struct
        {
            sys which;
            DWORD err;
            std::error_code want;
        } const cases[] = {
            {sys::WSAIoctl, WSAEFAULT,
             std::make_error_code(std::errc::operation_not_supported)},
            {sys::NtCreateFile, ERROR_GEN_FAILURE, win_err(ERROR_GEN_FAILURE)},
            {sys::CreateIoCompletionPort, ERROR_NO_SYSTEM_RESOURCES,
             win_err(ERROR_NO_SYSTEM_RESOURCES)},
            {sys::NtDeviceIoControlFile, ERROR_GEN_FAILURE,
             win_err(ERROR_GEN_FAILURE)},
        };
        for (auto const& c : cases)
        {
            io_context ioc(iocp);
            auto [s1, s2] = must(make_socket_pair(ioc));
            std::error_code refused;
            std::error_code served = std::make_error_code(std::errc::io_error);
            bool fired             = false;
            bool expired           = false;
            auto body              = [&]() -> capy::task<> {
                {
                    fault_scope f(c.which, c.err);
                    auto [ec] = co_await s1.wait(wait_type::read);
                    refused   = ec;
                    fired     = f.fired();
                }
                char const byte = 'x';
                auto [sec, n] =
                    co_await s2.write_some(capy::const_buffer(&byte, 1));
                std::ignore = n;
                auto [ec]   = co_await s1.wait(wait_type::read);
                served      = sec ? sec : ec;
                ioc.stop();
            };
            capy::run_async(ioc.get_executor())(body());
            capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
            ioc.run();
            BOOST_TEST(!expired);
            BOOST_TEST(fired);
            BOOST_TEST(refused == c.want);
            BOOST_TEST(!served);
            s1.close();
            s2.close();
        }
    }

    /* Sockets share helper handles, 32 to a handle.

       A helper is opened only when no group has room, and a socket
       that closes leaves its place to the next one.
    */
    void testSocketsShareHelperHandles()
    {
        if (!hook_is_live(sys::NtCreateFile))
        {
            skip_dead_hook("NtCreateFile");
            return;
        }
        constexpr int per_helper = 32;

        io_context ioc(iocp);
        std::vector<udp_socket> socks;
        socks.reserve(2 * per_helper + 9);
        // Counts the helpers opened; an arm this far out fails none.
        fault_scope helpers(sys::NtCreateFile, ERROR_GEN_FAILURE, 1u << 30);
        unsigned two_groups = 0;
        unsigned refilled   = 0;
        unsigned overflowed = 0;
        bool served         = true;
        bool expired        = false;
        // A UDP socket is writable at once. Its wait puts it in a
        // group, where it stays until it closes.
        auto join = [&](int n) -> capy::task<> {
            for (; n > 0; --n)
            {
                auto& s = socks.emplace_back(ioc);
                if (s.open() || s.bind(endpoint(ipv4_address::loopback(), 0)))
                    served = false;
                auto [ec] = co_await s.wait(wait_type::write);
                if (ec)
                    served = false;
            }
        };
        auto body = [&]() -> capy::task<> {
            co_await join(2 * per_helper);
            two_groups = helpers.count();
            for (int i = 0; i < 8; ++i)
                socks[i].close();
            co_await join(8);
            refilled = helpers.count();
            co_await join(1);
            overflowed = helpers.count();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(served);
        BOOST_TEST_EQ(two_groups, 2u);
        BOOST_TEST_EQ(refilled, 2u);
        BOOST_TEST_EQ(overflowed, 3u);
    }

    /* No wait reads the socket's error.

       Reading SO_ERROR resets it, and the error belongs to the read or
       write that follows, or to the library that owns the socket. So a
       read or write wait reports readiness and an error wait reports
       that the condition holds, all with no error.

       The peer is reset before the wait is registered, so the request
       finds the condition in hand and nothing here depends on a round
       landing between two coroutines.
    */
    void testWaitLeavesSoError()
    {
        for (wait_type w :
             {wait_type::read, wait_type::write, wait_type::error})
        {
            io_context ioc(iocp);
            auto [s1, s2] = must(make_socket_pair(ioc));
            std::optional<fault_scope> probe;
            std::error_code wec;
            bool probed  = false;
            bool premise = false;
            bool expired = false;
            auto body    = [&]() -> capy::task<> {
                // make_socket_pair leaves both ends on a zero linger,
                // so this is a reset rather than an orderly shutdown.
                s2.close();
                premise = wait_for_poll_error(s1);
                // Process-wide, so a read of SO_ERROR on any thread
                // trips it; nothing else calls getsockopt while it is
                // up.
                probe.emplace(sys::getsockopt, WSAENOTSOCK, 1u, any_thread);
                auto [ec] = co_await s1.wait(w);
                wec       = ec;
                probed    = probe->fired();
                probe.reset();
                ioc.stop();
            };
            capy::run_async(ioc.get_executor())(body());
            capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
            ioc.run();
            // A wait that never resolved leaves the one process-wide arm
            // claimed, and the next test to want one would abort.
            probe.reset();
            BOOST_TEST(!expired);
            BOOST_TEST(premise);
            BOOST_TEST(!probed);
            BOOST_TEST(!wec);
            BOOST_TEST(s1.is_open());
            s1.close();
        }
    }

    /* A handle closed behind the library's back ends its own wait and
       no other.

       The driver completes a poll request when the handle it names
       closes, whoever closed it.
    */
    void testWaitOnHandleClosedElsewhere()
    {
        io_context ioc(iocp);
        // Both pairs exist before anything is closed, so no socket id
        // freed below can come back as one of these.
        auto [s1, s2] = must(make_socket_pair(ioc));
        auto [h1, h2] = must(make_socket_pair(ioc));
        std::error_code eec, wec, lec;
        bool done_err  = false;
        bool done_late = false;
        bool expired   = false;
        auto parked    = [&]() -> capy::task<> {
            // Nothing raises the error condition on a healthy pair, so
            // this wait stays parked while the handle under it goes.
            auto [ec] = co_await s1.wait(wait_type::error);
            eec       = ec;
            done_err  = true;
            if (done_late)
                ioc.stop();
        };
        auto breaker = [&]() -> capy::task<> {
            ::closesocket(static_cast<SOCKET>(s1.native_handle()));
            auto [wc] = co_await h1.wait(wait_type::write);
            wec       = wc;
            auto [lc] = co_await h2.wait(wait_type::write);
            lec       = lc;
            done_late = true;
            if (done_err)
                ioc.stop();
        };
        capy::run_async(ioc.get_executor())(parked());
        capy::run_async(ioc.get_executor())(breaker());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(done_err);
        BOOST_TEST(done_late);
        // The wait on the dead handle is answered, with no error like
        // any wait whose events came: the next call on the socket
        // names the failure.
        BOOST_TEST(!eec);
        BOOST_TEST(!wec);
        BOOST_TEST(!lec);
        // s1's handle is already gone; this closes a socket id no
        // later call of this test's own asked for.
        s1.close();
        s2.close();
        h1.close();
        h2.close();
    }

    /* A wait that starts on a handle already closed behind the
       library's back names the failure as a read on it does.
    */
    void testWaitOnHandleAlreadyClosed()
    {
        io_context ioc(iocp);
        auto [s1, s2] = must(make_socket_pair(ioc));
        std::error_code wec, rec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            ::closesocket(static_cast<SOCKET>(s1.native_handle()));
            auto [wc]    = co_await s1.wait(wait_type::read);
            wec          = wc;
            char c       = 0;
            auto [rc, n] = co_await s1.read_some(capy::mutable_buffer(&c, 1));
            std::ignore  = n;
            rec          = rc;
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(wec == std::errc::not_a_socket);
        BOOST_TEST(rec == std::errc::not_a_socket);
        // s1's handle is already gone, as in the test above.
        s1.close();
        s2.close();
    }

    /* A context whose extension-pointer bootstrap never ran.

       win_tcp_service::load_extension_functions creates one socket to
       ask Winsock for ConnectEx and AcceptEx; failing that socket
       leaves both pointers null for the whole
       context. That is the one arm that reaches all three call sites
       which refuse an operation because the pointer is missing --
       testTcpExtensionPointerMissing fails the query instead and
       reaches only the tcp connect.
    */
    void testExtensionPointersMissing()
    {
        // The bootstrap's socket is the first WSASocketW after the
        // arm: services are created on first use, so it runs when the
        // first tcp object is created, not at context construction.
        // The wakeup pair uses ::socket. The arm is spent by the time
        // the rest of the test runs.
        fault_scope arm(sys::WSASocketW, WSAEMFILE);
        io_context ioc(iocp);

        temp_socket_dir dir;
        auto const ep = test::must(corosio::make_local_endpoint(dir.path()));
        tcp_acceptor acc(ioc, loopback());
        BOOST_TEST(arm.fired());
        local_stream_acceptor lacc(ioc);
        BOOST_TEST(!lacc.open());
        BOOST_TEST(!lacc.bind(ep, bind_option::unlink_existing));
        BOOST_TEST(!lacc.listen());
        std::error_code tec, lec, cec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            {
                // The accepted socket is created before the pointer is
                // consulted, so the refusal owns closing it.
                tcp_socket server(ioc);
                auto [ec] = co_await acc.accept(server);
                tec       = ec;
                BOOST_TEST(!server.is_open());
            }
            {
                local_stream_socket peer(ioc);
                auto [ec] = co_await lacc.accept(peer);
                lec       = ec;
                BOOST_TEST(!peer.is_open());
            }
            {
                local_stream_socket c(ioc);
                BOOST_TEST(!c.open());
                auto [ec] = co_await c.connect(ep);
                cec       = ec;
                BOOST_TEST(c.is_open());
            }
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(tec == std::errc::operation_not_supported);
        BOOST_TEST(lec == std::errc::operation_not_supported);
        BOOST_TEST(cec == std::errc::operation_not_supported);
    }

    // Adoption on the acceptors, which learn the family and type from
    // SO_PROTOCOL_INFOW the way the sockets do and associate before
    // letting go of what they held.
    void testAcceptorAssignFails()
    {
        io_context ioc(iocp);
        {
            auto h = make_native_socket(AF_INET, SOCK_STREAM);
            make_native_adoptable(h);
            expect_no_handle_leak([&] {
                {
                    tcp_acceptor acc(ioc);
                    fault_scope f(sys::getsockopt, WSAENOTSOCK);
                    BOOST_TEST(acc.assign(h) == std::errc::not_a_socket);
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!acc.is_open());
                }
                {
                    tcp_acceptor acc(ioc);
                    fault_scope f(
                        sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                    BOOST_TEST(
                        acc.assign(h) == win_err(ERROR_INVALID_PARAMETER));
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!acc.is_open());
                }
            });
            BOOST_TEST(native_socket_valid(h));
            close_native_socket(h);
        }
        {
            auto h = make_native_socket(AF_UNIX, SOCK_STREAM);
            make_native_adoptable(h);
            expect_no_handle_leak([&] {
                {
                    local_stream_acceptor acc(ioc);
                    fault_scope f(sys::getsockopt, WSAENOTSOCK);
                    BOOST_TEST(acc.assign(h) == std::errc::not_a_socket);
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!acc.is_open());
                }
                {
                    local_stream_acceptor acc(ioc);
                    fault_scope f(
                        sys::CreateIoCompletionPort, ERROR_INVALID_PARAMETER);
                    BOOST_TEST(
                        acc.assign(h) == win_err(ERROR_INVALID_PARAMETER));
                    BOOST_TEST(f.fired());
                    BOOST_TEST(!acc.is_open());
                }
            });
            BOOST_TEST(native_socket_valid(h));
            close_native_socket(h);
        }
    }

    // The acceptor's own option surface, which the socket suite covers
    // for sockets only.
    void testAcceptorOptionsFail()
    {
        io_context ioc(iocp);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        {
            fault_scope f(sys::setsockopt, WSAENOTSOCK);
            BOOST_TEST(
                acc.set_option(socket_option::reuse_address(true)) ==
                std::errc::not_a_socket);
            BOOST_TEST(f.fired());
        }
        {
            fault_scope f(sys::getsockopt, WSAENOTSOCK);
            auto [gec, gopt] = acc.get_option<socket_option::reuse_address>();
            BOOST_TEST(gec == std::errc::not_a_socket);
            BOOST_TEST(!gopt.value());
            BOOST_TEST(f.fired());
        }
        BOOST_TEST(acc.is_open());
    }

    /* The AF_UNIX legs that refuse before the kernel takes the work.

       Each of these is the initiating call reporting a Winsock error
       inline, which the service publishes through on_completion rather
       than through a completion packet, plus the synchronous shutdown
       the socket answers for itself.
    */
    void testLocalIoFails()
    {
        io_context ioc(iocp);
        temp_socket_dir dir;
        auto const ep = test::must(corosio::make_local_endpoint(dir.path()));
        local_stream_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.bind(ep, bind_option::unlink_existing));
        BOOST_TEST(!acc.listen());
        char buf[8] = {};
        char out[4] = "abc";
        std::error_code rec, wec, sdec;
        bool expired = false;
        auto body    = [&]() -> capy::task<> {
            local_stream_socket c(ioc), peer(ioc);
            BOOST_TEST(!c.open());
            {
                auto [ec] = co_await c.connect(ep);
                BOOST_TEST(!ec);
            }
            {
                auto [ec] = co_await acc.accept(peer);
                BOOST_TEST(!ec);
            }
            {
                fault_scope f(sys::WSARecv, WSAECONNRESET);
                auto [ec, n] = co_await c.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                std::ignore = n;
                rec         = ec;
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::WSASend, WSAENOBUFS);
                auto [ec, n] =
                    co_await c.write_some(capy::const_buffer(out, 3));
                std::ignore = n;
                wec         = ec;
                BOOST_TEST(f.fired());
            }
            {
                fault_scope f(sys::shutdown, WSAENOTCONN);
                sdec = c.shutdown(local_stream_socket::shutdown_both);
                BOOST_TEST(f.fired());
            }
            c.cancel();
            peer.cancel();
            c.close();
            peer.close();
            ioc.stop();
        };
        capy::run_async(ioc.get_executor())(body());
        capy::run_async(ioc.get_executor())(stop_guard(ioc, expired));
        ioc.run();
        BOOST_TEST(!expired);
        BOOST_TEST(rec == std::errc::connection_reset);
        BOOST_TEST(wec == win_err(WSAENOBUFS));
        BOOST_TEST(sdec == win_err(WSAENOTCONN));
    }

    void run()
    {
        testSchedulerConstructFails();
        testFirstTimerWithoutTimerThread();
        testTimerWithoutHighResolution();
        testTimerStartsNoThread();
        testTimerThreadWithoutWaitPacket();
        testTimerPacketAttachFails();
        testTimerThreadWaitFails();
        testStopPostFails();
        testStopPostZeroLastErrorReported();
        testStopPostRetried();
        testStopPostFailureRetriedByRun();
        testStopPostRetryFailureRecorded();
        testPostFallbackRuns();
        testPostDeferredFallbackRuns();
        testInlineCompletionPostFails();
        testRunLoopDequeueFails();
        testWorkFinishedStopPostRetried();
        testWorkFinishedStopPostFails();
        testRunOneStopPostRetried();
        testRunOneStopPostFails();
        testPollOneStopPostFails();
        testTcpOpenFails();
        testTcpAssignFails();
        testTcpBindFails();
        testTcpOptionsFail();
        testTcpReleaseIgnoresDissociate();
        testTcpExtensionPointerMissing();
        testTcpConnectFails();
        testTcpReadWriteFails();
        testAcceptorOpenFails();
        testAcceptorOptionsFail();
        testAcceptorAssignFails();
        testAcceptFails();
        testAcceptReadsAcceptExAddresses();
        testAcceptWithoutGetAcceptExSockaddrs();
        testExtensionPointersMissing();
        testUdpSetupFails();
        testUdpIoFails();
        testWaitRefusedBySystem();
        testSocketsShareHelperHandles();
        testWaitLeavesSoError();
        testWaitOnHandleClosedElsewhere();
        testWaitOnHandleAlreadyClosed();
        testLocalSetupFails();
        testLocalConnectAcceptFails();
        testLocalIoFails();
    }
};

TEST_SUITE(iocp_faults, "boost.corosio.fault.iocp");

} // namespace boost::corosio::test::fault

#endif
