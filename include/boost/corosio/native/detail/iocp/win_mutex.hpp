//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_MUTEX_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_MUTEX_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

namespace boost::corosio::detail {

/** Non-recursive mutex using Windows SRWLOCK.

    Uses Slim Reader/Writer Locks (`SRWLOCK`), matching Boost.Asio's
    modern `win_mutex`. Compared to `CRITICAL_SECTION` (40 bytes on x64,
    plus constructor/destructor NTDLL calls and the historical
    `0x80000000` pre-allocation flag that inadvertently sets the low
    24-bit spin count to zero), `SRWLOCK` is pointer-sized (8 bytes),
    statically initialized via `SRWLOCK_INIT` with zero syscalls on
    construction or destruction, and performs adaptive spinning in
    user space before entering a kernel wait.

    When disabled via `set_enabled(false)`, all locking operations
    become no-ops. This supports single-threaded (lockless) mode
    where cross-thread access is undefined behavior.

    Satisfies the Lockable named requirement and is compatible
    with `std::lock_guard`, `std::unique_lock`, and `std::scoped_lock`.
*/
class win_mutex
{
public:
    constexpr win_mutex() noexcept = default;
    ~win_mutex()                   = default;

    win_mutex(win_mutex const&)            = delete;
    win_mutex& operator=(win_mutex const&) = delete;

    void set_enabled(bool v) noexcept
    {
        enabled_ = v;
    }
    bool enabled() const noexcept
    {
        return enabled_;
    }

    void lock() noexcept
    {
        if (enabled_)
            ::AcquireSRWLockExclusive(&srw_);
    }

    void unlock() noexcept
    {
        if (enabled_)
            ::ReleaseSRWLockExclusive(&srw_);
    }

    bool try_lock() noexcept
    {
        return !enabled_ || ::TryAcquireSRWLockExclusive(&srw_) != 0;
    }

private:
    ::SRWLOCK srw_ = SRWLOCK_INIT;
    bool enabled_  = true;
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_MUTEX_HPP
