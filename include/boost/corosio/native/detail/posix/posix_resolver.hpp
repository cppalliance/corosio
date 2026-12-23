//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/detail/thread_pool.hpp>
#include <boost/corosio/native/detail/coro_op.hpp>
#include <boost/corosio/native/detail/op_cache.hpp>

#include <boost/corosio/detail/scheduler.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <coroutine>
#include <boost/capy/error.hpp>

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>

/*
    POSIX Resolver Service
    ======================

    POSIX getaddrinfo() is a blocking call that cannot be monitored with
    epoll/kqueue/io_uring. Blocking calls are dispatched to a shared
    resolver_thread_pool service which reuses threads across operations.

    Cancellation
    ------------
    getaddrinfo() cannot be interrupted mid-call. We use an atomic flag to
    indicate cancellation was requested. The worker thread checks this flag
    after getaddrinfo() returns and reports the appropriate error.

    Class Hierarchy
    ---------------
    - posix_resolver_service (execution_context service, one per context)
        - Owns all posix_resolver instances via a recycling object_pool
        - Stores scheduler* for posting completions
    - posix_resolver (one per resolver object)
        - Caches resolve_op and reverse_resolve_op records for reuse,
          one per lookup in flight
        - Each op holds an object_ref keepalive while its pool work is
          in flight, preventing premature destruction
    - resolve_op (forward resolution state)
        - Uses getaddrinfo() to resolve host/service to endpoints
    - reverse_resolve_op (reverse resolution state)
        - Uses getnameinfo() to resolve endpoint to host/service

    Completion Flow
    ---------------
    Forward resolution:
    1. resolve() takes a record, hands it to the awaiter, and posts
       its work to the thread pool
    2. Pool thread runs getaddrinfo() (blocking)
    3. Pool thread keeps the addrinfo list in the record
    4. Pool thread posts the record to queue completion
    5. Scheduler invokes the record, which resumes the coroutine
    6. The resumed coroutine converts the list via take_results(),
       which returns the record to its cache

    Reverse resolution follows the same pattern using getnameinfo().

    Any number of lookups may be in flight; each has its own record.

    Shutdown
    --------
    The resolver service cancels all resolvers and releases the
    service's own reference on each; the recycling pool frees (rather
    than recycles) once each resolver's in-flight pool work also
    releases its reference. The thread pool service shuts down
    separately via execution_context service ordering, joining all
    worker threads.
*/

namespace boost::corosio::detail {

class scheduler;

namespace posix_resolver_detail {

// Convert resolve_flags to addrinfo ai_flags
int flags_to_hints(resolve_flags flags);

// Convert reverse_flags to getnameinfo NI_* flags
int flags_to_ni_flags(reverse_flags flags);

// Convert addrinfo results to endpoints
std::vector<endpoint> convert_results(struct addrinfo* ai);

// Convert getaddrinfo error codes to std::error_code
std::error_code make_gai_error(int gai_err, int sys_errno = 0);

} // namespace posix_resolver_detail

class posix_resolver_service;

/** Resolver implementation for POSIX backends.

    Each lookup in flight has its own operation record, taken from a
    cache that grows to the most lookups the resolver has had in
    flight at once, so a resolver that is reused allocates nothing.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe.
*/
class posix_resolver final
    : public resolver::implementation
    , public intrusive_list<posix_resolver>::node
{
    friend class posix_resolver_service;

public:
    /// Thread-pool hook embedded in an op, pointing back to it.
    template<class Op>
    struct pool_op : pool_work_item
    {
        Op* op = nullptr;
    };

    // resolve_op - operation state for a single DNS resolution

    struct resolve_op : coro_op
    {
        /// The service whose context counts this op as work.
        posix_resolver_service* svc = nullptr;

        /// Runs the lookup on the thread pool.
        pool_op<resolve_op> work;

        // Input parameters (owned copies for thread safety)
        std::string host;
        std::string service;
        resolve_flags flags = resolve_flags::none;

        // The lookup's own list, kept until take_results() converts it
        // on the awaiter's thread, or the op is reused or destroyed.
        addrinfo* results = nullptr;
        int gai_error     = 0;
        int sys_errno     = 0;

        resolve_op() = default;

        ~resolve_op() override
        {
            free_results();
        }

        void free_results() noexcept
        {
            if (results)
                ::freeaddrinfo(std::exchange(results, nullptr));
        }

        void reset() noexcept;
        void operator()() override;
        void destroy() override;
    };

    // reverse_resolve_op - operation state for reverse DNS resolution

    struct reverse_resolve_op : coro_op
    {
        /// The service whose context counts this op as work.
        posix_resolver_service* svc = nullptr;

        /// Runs the lookup on the thread pool.
        pool_op<reverse_resolve_op> work;

        // Input parameters
        endpoint ep;
        reverse_flags flags = reverse_flags::none;

        // Filled by getnameinfo on the worker thread; take_name() copies
        // them out on the awaiter's thread.
        char host[NI_MAXHOST]{};
        char service[NI_MAXSERV]{};
        int gai_error = 0;
        int sys_errno = 0;

        reverse_resolve_op() = default;

        void reset() noexcept;
        void operator()() override;
        void destroy() override;
    };

    explicit posix_resolver(posix_resolver_service& svc) noexcept;

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after posix_resolver_service for its complete type.
    void retire() noexcept override;

    /** Reset for recycling.

        Each op's own `reset()` already clears its inputs and results
        (keeping the input strings' capacity, the whole point of
        recycling), run when the record is next taken. refs_ cannot
        reach zero while a resolve is in flight (the op's `object_ref`
        holds a reference for the duration), so asserting `stop_cb`
        disengaged on every op is a precondition check, not a
        defensive one.

        @pre refs_ == 0, no resolve in flight.
    */
    void reuse() noexcept
    {
        resolves_.for_each([](resolve_op& op) {
            BOOST_COROSIO_ASSERT(!op.stop_cb);
            op.free_results();
        });
        reverses_.for_each([]([[maybe_unused]] reverse_resolve_op& op) {
            BOOST_COROSIO_ASSERT(!op.stop_cb);
        });
        // A caller destroyed after its lookup finished, but before it
        // took the result, never gave its record back.
        resolves_.release_all();
        reverses_.release_all();
    }

    std::coroutine_handle<> resolve(
        capy::coro_chain&&,
        capy::executor_ref,
        std::string_view host,
        std::string_view service,
        resolve_flags flags,
        std::stop_token,
        std::error_code*,
        void**) override;

    std::vector<endpoint> take_results(void* op) override;

    void drop_results(void* op) noexcept override;

    std::coroutine_handle<> reverse_resolve(
        capy::coro_chain&&,
        capy::executor_ref,
        endpoint const& ep,
        reverse_flags flags,
        std::stop_token,
        std::error_code*,
        void**) override;

    endpoint_name take_name(void* op) override;

    void drop_name(void* op) noexcept override;

    void cancel() noexcept override;

    /// Records for forward resolutions (guarded by `cache_mutex_`).
    op_cache<resolve_op> resolves_;

    /// Records for reverse resolutions (guarded by `cache_mutex_`).
    op_cache<reverse_resolve_op> reverses_;

    /// Execute blocking `getaddrinfo()` on a pool thread.
    static void do_resolve_work(pool_work_item*) noexcept;

    /// Execute blocking `getnameinfo()` on a pool thread.
    static void do_reverse_resolve_work(pool_work_item*) noexcept;

    /// Destroy a forward resolution the pool shut down before running.
    static void destroy_resolve_work(pool_work_item*) noexcept;

    /// Destroy a reverse resolution the pool shut down before running.
    static void destroy_reverse_resolve_work(pool_work_item*) noexcept;

private:
    /// Take a record from @p c.
    template<class Op>
    Op& acquire_op(op_cache<Op>& c) noexcept
    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        return c.acquire();
    }

    /// Return a record to @p c.
    template<class Op>
    void release_op(op_cache<Op>& c, Op& op) noexcept
    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        c.release(op);
    }

    std::mutex cache_mutex_;
    posix_resolver_service& svc_;
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_HPP
