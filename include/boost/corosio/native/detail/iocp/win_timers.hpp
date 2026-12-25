//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_windows.hpp>

#include <atomic>
#include <chrono>
#include <memory>

// Absent from SDKs older than Windows 10 version 1803.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace boost::corosio::detail {

/** Abstract interface for timer wakeup mechanisms.

    Queues a packet to the IOCP to trigger timer processing.
*/
class win_timers
{
protected:
    std::atomic<long>* dispatch_required_;

public:
    using time_point = std::chrono::steady_clock::time_point;

    explicit win_timers(std::atomic<long>* dispatch_required) noexcept
        : dispatch_required_(dispatch_required)
    {
    }

    virtual ~win_timers() = default;

    /// Start delivering wakeups; return false, keeping nothing, if
    /// the resources for them cannot be created.
    virtual bool start()                                = 0;
    virtual void stop()                                 = 0;
    virtual void update_timeout(time_point next_expiry) = 0;

    /** Called by the thread that dequeued a key_timer packet.

        @return 0, or the error that keeps the next one from coming.
    */
    virtual DWORD on_packet() noexcept
    {
        return 0;
    }
};

/// Return started timers, or null if nothing can deliver wakeups.
std::unique_ptr<win_timers>
make_win_timers(void* iocp_handle, std::atomic<long>* dispatch_required);

inline void*
create_waitable_timer() noexcept
{
    // A plain timer fires on the clock tick, up to 15.6 ms late. A
    // system older than Windows 10 version 1803 refuses the flag.
    void* timer = ::CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        TIMER_ALL_ACCESS);
    if (!timer)
        timer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    return timer;
}

inline void
set_waitable_timer(void* timer, win_timers::time_point next_expiry) noexcept
{
    auto now = std::chrono::steady_clock::now();
    LARGE_INTEGER due_time;

    if (next_expiry <= now)
    {
        // Already expired - fire immediately
        due_time.QuadPart = 0;
    }
    else if (next_expiry == (win_timers::time_point::max)())
    {
        // No timers - set far future (max 49 days in 100ns units)
        due_time.QuadPart = -LONGLONG(49) * 24 * 60 * 60 * 10000000LL;
    }
    else
    {
        // Convert duration to 100ns units (negative = relative)
        auto duration = next_expiry - now;
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration)
                      .count();
        due_time.QuadPart = -(ns / 100);
        if (due_time.QuadPart == 0)
            due_time.QuadPart = -1; // At least 100ns
    }

    ::SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, FALSE);
}

} // namespace boost::corosio::detail

// Include concrete implementations needed by make_win_timers
#include <boost/corosio/native/detail/iocp/win_timers_packet.hpp>
#include <boost/corosio/native/detail/iocp/win_timers_thread.hpp>

namespace boost::corosio::detail {

// GCC speculates the packet's destructor behind the delete of `timers`
// and flags its accesses where the pointer holds the smaller thread
// object.
BOOST_COROSIO_GCC_WARNING_PUSH
BOOST_COROSIO_GCC_WARNING_DISABLE("-Warray-bounds")
inline std::unique_ptr<win_timers>
make_win_timers(void* iocp_handle, std::atomic<long>* dispatch_required)
{
    // The thread serves a system whose ntdll lacks the wait packet.
    std::unique_ptr<win_timers> timers =
        std::make_unique<win_timers_packet>(iocp_handle, dispatch_required);
    if (timers->start())
        return timers;
    timers =
        std::make_unique<win_timers_thread>(iocp_handle, dispatch_required);
    if (timers->start())
        return timers;
    return nullptr;
}
BOOST_COROSIO_GCC_WARNING_POP

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_HPP
