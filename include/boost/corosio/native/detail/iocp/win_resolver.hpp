//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>

// GetAddrInfoExW requires Windows 8 or later
#if !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0602)
#error "corosio resolver requires Windows 8 or later (_WIN32_WINNT >= 0x0602)"
#endif

#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/detail/thread_pool.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/corosio/detail/intrusive.hpp>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/corosio/native/detail/iocp/win_wsa_init.hpp>

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/native/detail/op_cache.hpp>

#include <mutex>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>

#include <ws2tcpip.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

// MinGW may not have GetAddrInfoExCancel declared
#if defined(__MINGW32__) || defined(__MINGW64__)
extern "C"
{
    INT WSAAPI GetAddrInfoExCancel(LPHANDLE lpHandle);
}
#endif

/*
    Windows IOCP Resolver Service
    =============================

    This header declares the Windows resolver implementation.

    Forward Resolution (GetAddrInfoExW)
    -----------------------------------
    Uses the native async GetAddrInfoExW API which provides completion
    callbacks that integrate with IOCP. This avoids worker threads for
    forward DNS lookups.

    Reverse Resolution (GetNameInfoW)
    ---------------------------------
    Unlike GetAddrInfoExW, GetNameInfoW has no async variant. Reverse
    resolution dispatches the blocking call to the shared
    resolver_thread_pool service.

    Class Hierarchy
    ---------------
    - win_resolver_service (execution_context::service)
        - Owns all win_resolver instances through a recycling object_pool
        - Coordinates with win_scheduler for work tracking
    - win_resolver (one per resolver object)
        - Contains embedded resolve_op and reverse_resolve_op
        - Kept alive during I/O by each op's intrusive object_ref_
    - resolve_op (overlapped_op subclass)
        - OVERLAPPED base enables IOCP integration
        - Static completion() callback invoked by Windows
    - reverse_resolve_op (overlapped_op subclass)
        - Used by pool thread for reverse resolution

    Shutdown
    --------
    The resolver service cancels all resolvers; each then stays alive
    until its own in-flight completion drains, same as every other
    pooled impl. The thread pool service shuts down separately via
    execution_context service ordering, joining all worker threads.

    Cancellation
    ------------
    GetAddrInfoExCancel() can cancel in-progress forward resolutions.
    Reverse resolution checks an atomic cancelled flag after GetNameInfoW
    returns. The cancel() method sets flags and calls the Windows cancel API.

    Concurrent Lookups
    ------------------
    Any number of lookups may be in flight; each has its own record,
    taken from a cache that grows to the most the resolver has had in
    flight at once.
*/

/*
    Windows IOCP Resolver Implementation
    ====================================

    See above for architecture overview.

    Forward Resolution (GetAddrInfoExW)
    -----------------------------------
    1. resolve() converts host/service to wide strings (Windows API requirement)
    2. GetAddrInfoExW() is called with our completion callback
    3. If it returns WSA_IO_PENDING, completion comes later via callback
    4. If it returns immediately (0 or error), we post completion manually
    5. completion() callback stores error, posts op
    6. The op resumes the coroutine, which converts the results via
       take_results() and so returns the op to its cache

    Reverse Resolution (GetNameInfoW)
    ---------------------------------
    Unlike GetAddrInfoExW, GetNameInfoW has no async variant. The blocking
    call is dispatched to the shared resolver_thread_pool:
    1. reverse_resolve() posts work to the thread pool
    2. Pool thread calls GetNameInfoW() (blocking) into the op's buffers
    3. Pool thread posts completion to scheduler
    4. The op resumes the coroutine, which converts the wide results to
       UTF-8 via take_name() and so returns the op to its cache

    String Conversion
    -----------------
    Windows APIs require wide strings. We use MultiByteToWideChar for
    UTF-8 to UTF-16 and WideCharToMultiByte for UTF-16 to UTF-8.

    Work Tracking
    -------------
    work_started() is called before async operations to keep io_context alive.
    work_finished() is called when the posted operation completes or is
    drained at shutdown.
*/

namespace boost::corosio::detail {

class win_resolver_service;
class win_resolver;
struct reverse_resolve_op;

/// Thread-pool hook embedded in a reverse resolve, pointing back to it.
struct reverse_pool_op : pool_work_item
{
    reverse_resolve_op* op = nullptr;
};

/** Resolve operation state. */
struct resolve_op : overlapped_op
{
    // The lookup's own list, kept until take_results() converts it on
    // the awaiter's thread, or the op is reused or destroyed.
    ADDRINFOEXW* results = nullptr;

    // GetAddrInfoExW reads these past the frame that starts the lookup.
    ADDRINFOEXW hints{};

    HANDLE cancel_handle = nullptr;
    std::string host;
    std::string service;
    std::wstring host_w;
    std::wstring service_w;
    win_resolver* impl = nullptr;

    /** Completion callback for GetAddrInfoExW. */
    static void CALLBACK completion(DWORD dwError, DWORD bytes, OVERLAPPED* ov);

    /// Cancel the in-flight lookup on a stop request.
    static void do_cancel_impl(overlapped_op* base) noexcept;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);

    resolve_op() noexcept;

    ~resolve_op() override
    {
        free_results();
    }

    void free_results() noexcept
    {
        if (results)
            ::FreeAddrInfoExW(std::exchange(results, nullptr));
    }
};

/** Reverse resolve operation state. */
struct reverse_resolve_op : overlapped_op
{
    endpoint ep;
    reverse_flags flags = reverse_flags::none;
    // Filled by GetNameInfoW on the worker thread; take_name() converts
    // them on the awaiter's thread.
    wchar_t host[NI_MAXHOST]{};
    wchar_t service[NI_MAXSERV]{};
    int gai_error      = 0;
    win_resolver* impl = nullptr;

    /// Runs GetNameInfoW on the thread pool.
    reverse_pool_op work;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);

    reverse_resolve_op() noexcept;
};

/** Resolver implementation for IOCP-based async DNS.

    Each lookup in flight has its own operation record, taken from a
    cache that grows to the most lookups the resolver has had in
    flight at once, so a resolver that is reused allocates nothing.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe.

    @note Internal implementation detail. Users interact with resolver class.
*/
class win_resolver final
    : public resolver::implementation
    , public intrusive_list<win_resolver>::node
{
    friend class win_resolver_service;
    friend struct resolve_op;
    friend struct reverse_resolve_op;

public:
    explicit win_resolver(win_resolver_service& svc) noexcept;

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after `win_resolver_service` is complete (needs `svc_.pool_`).
    void retire() noexcept override;

    /** Reset recycled state for reuse.

        Frees lookup lists no awaiter took. Does not clear the input
        strings -- the next `resolve()`/`reverse_resolve()` overwrites
        them, preserving allocated capacity. Each op's own `reset()`
        re-seeds its `OVERLAPPED` fields, so they are not zeroed here.

        @pre refs_ == 0, no wait in flight.
    */
    void reuse() noexcept;

    std::coroutine_handle<> resolve(
        capy::coro_chain&&,
        capy::executor_ref,
        std::string_view host,
        std::string_view service,
        resolve_flags flags,
        std::stop_token,
        std::error_code*,
        void**) override;

    std::vector<endpoint> take_results(void* record) override;

    void drop_results(void* record) noexcept override;

    std::coroutine_handle<> reverse_resolve(
        capy::coro_chain&&,
        capy::executor_ref,
        endpoint const& ep,
        reverse_flags flags,
        std::stop_token,
        std::error_code*,
        void**) override;

    endpoint_name take_name(void* record) override;

    void drop_name(void* record) noexcept override;

    void cancel() noexcept override;

    /// Records for forward resolutions (guarded by `mutex_`).
    op_cache<resolve_op> resolves_;

    /// Records for reverse resolutions (guarded by `mutex_`).
    op_cache<reverse_resolve_op> reverses_;

    /// Execute blocking `GetNameInfoW()` on a pool thread.
    static void do_reverse_resolve_work(pool_work_item*) noexcept;

    /// Destroy a reverse resolution the pool shut down before running.
    static void destroy_reverse_resolve_work(pool_work_item*) noexcept;

private:
    /// Cancel @p op's forward lookup if it is in flight.
    void cancel_lookup(resolve_op& op) noexcept;

    /// Take a record from @p c.
    template<class Op>
    Op& acquire_op(op_cache<Op>& c) noexcept
    {
        std::lock_guard<win_mutex> lock(mutex_);
        return c.acquire();
    }

    /// Return a record to @p c.
    template<class Op>
    void release_op(op_cache<Op>& c, Op& op) noexcept
    {
        std::lock_guard<win_mutex> lock(mutex_);
        c.release(op);
    }

    // Guards the caches and each record's cancel handle: the handle dies
    // when the completion callback is entered, so cancel() and that
    // callback must not both claim it. Held across the claim only:
    // GetAddrInfoExCancel can wait on the callback.
    win_mutex mutex_;

    win_resolver_service& svc_;
};

inline void
win_resolver::reuse() noexcept
{
    resolves_.for_each([](resolve_op& op) {
        BOOST_COROSIO_ASSERT(!op.stop_cb);
        BOOST_COROSIO_ASSERT(op.cancel_handle == nullptr);
        op.free_results();
    });
    reverses_.for_each([]([[maybe_unused]] reverse_resolve_op& op) {
        BOOST_COROSIO_ASSERT(!op.stop_cb);
    });
    // A caller destroyed after its lookup finished, but before it took
    // the result, never gave its record back.
    resolves_.release_all();
    reverses_.release_all();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_HPP
