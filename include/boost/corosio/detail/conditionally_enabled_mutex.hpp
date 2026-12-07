//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_CONDITIONALLY_ENABLED_MUTEX_HPP
#define BOOST_COROSIO_DETAIL_CONDITIONALLY_ENABLED_MUTEX_HPP

#include <mutex>

namespace boost::corosio::detail {

/* Mutex wrapper that becomes a no-op when disabled.

   When enabled (the default), lock/unlock delegate to an
   underlying std::mutex. When disabled, all operations are
   no-ops. The enabled flag is fixed after construction.

   scoped_lock tracks ownership with a single bool instead of
   wrapping std::unique_lock<std::mutex>, avoiding unique_lock's
   exception paths and extra state on every lock/unlock; the
   condvar wait path adopts the underlying mutex temporarily.
*/
class conditionally_enabled_mutex
{
    friend class conditionally_enabled_event;

    std::mutex mutex_;
    bool enabled_;

public:
    explicit conditionally_enabled_mutex(bool enabled = true) noexcept
        : enabled_(enabled)
    {
    }

    conditionally_enabled_mutex(conditionally_enabled_mutex const&) = delete;
    conditionally_enabled_mutex&
    operator=(conditionally_enabled_mutex const&) = delete;

    bool enabled() const noexcept
    {
        return enabled_;
    }

    void set_enabled(bool v) noexcept
    {
        enabled_ = v;
    }

    // Lockable interface — allows std::lock_guard<conditionally_enabled_mutex>
    void lock()
    {
        if (enabled_)
            mutex_.lock();
    }
    void unlock() noexcept
    {
        if (enabled_)
            mutex_.unlock();
    }
    bool try_lock() noexcept
    {
        return !enabled_ || mutex_.try_lock();
    }

    class scoped_lock
    {
        friend class conditionally_enabled_event;

        conditionally_enabled_mutex& mutex_;
        bool locked_ = false;

    public:
        ~scoped_lock()
        {
            if (locked_)
                mutex_.mutex_.unlock();
        }

        explicit scoped_lock(conditionally_enabled_mutex& m) : mutex_(m)
        {
            if (mutex_.enabled_)
            {
                mutex_.mutex_.lock();
                locked_ = true;
            }
        }

        scoped_lock(scoped_lock const&)            = delete;
        scoped_lock& operator=(scoped_lock const&) = delete;

        void lock()
        {
            if (mutex_.enabled_ && !locked_)
            {
                mutex_.mutex_.lock();
                locked_ = true;
            }
        }

        void unlock() noexcept
        {
            if (locked_)
            {
                mutex_.mutex_.unlock();
                locked_ = false;
            }
        }

        bool owns_lock() const noexcept
        {
            return locked_;
        }
    };
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_DETAIL_CONDITIONALLY_ENABLED_MUTEX_HPP
