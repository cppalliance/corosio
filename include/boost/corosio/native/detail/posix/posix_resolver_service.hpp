//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/native/detail/posix/posix_resolver.hpp>
#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/detail/thread_pool.hpp>

#include <cerrno>
#include <memory>
#include <vector>

namespace boost::corosio::detail {

/** Resolver service for POSIX backends.

    Owns all posix_resolver instances. Thread lifecycle is managed
    by the thread_pool service.
*/
class BOOST_COROSIO_DECL posix_resolver_service final
    : public capy::execution_context::service
    , public io_object::io_service
{
    friend class posix_resolver;

public:
    using key_type = posix_resolver_service;

    explicit posix_resolver_service(capy::execution_context& ctx)
        : sched_(&get_scheduler(ctx))
        , pool_(ctx)
    {
    }

    ~posix_resolver_service() override = default;

    posix_resolver_service(posix_resolver_service const&)            = delete;
    posix_resolver_service& operator=(posix_resolver_service const&) = delete;

    io_object::implementation* construct() override;

    void destroy(io_object::implementation* p) override
    {
        auto& impl = static_cast<posix_resolver&>(*p);
        impl.cancel();
        release(&impl);
    }

    void shutdown() override;

    void post(scheduler_op* op);

    /** Return the resolver thread pool.

        The pool's service is created on first use, so this can fail
        where a plain accessor could not. Its workers start later, on
        the first post, and a thread the system refuses there is
        reported by that post rather than thrown here.

        @throws std::bad_alloc If the service cannot be allocated.

        @return The context's shared blocking-I/O pool.

        @see thread_pool_ref::get
    */
    thread_pool& pool()
    {
        return pool_.get();
    }

    /// True when the resolver thread pool is unavailable: the `unsafe` tier,
    /// whose lockless scheduler cannot accept the pool's cross-thread
    /// completions.
    bool resolver_unavailable() const noexcept
    {
        return sched_->scheduler_locking_disabled();
    }

    /// Count an operation as work on this service's context.
    void work_started() noexcept
    {
        sched_->work_started();
    }

    /// Release a count taken by @ref work_started.
    void work_finished() noexcept
    {
        sched_->work_finished();
    }

private:
    scheduler* sched_;
    thread_pool_ref pool_;
    object_pool<posix_resolver> object_pool_;
};

// ---------------------------------------------------------------------------
// Inline implementation
// ---------------------------------------------------------------------------

// posix_resolver_detail helpers

inline int
posix_resolver_detail::flags_to_hints(resolve_flags flags)
{
    int hints = 0;

    if ((flags & resolve_flags::passive) != resolve_flags::none)
        hints |= AI_PASSIVE;
    if ((flags & resolve_flags::numeric_host) != resolve_flags::none)
        hints |= AI_NUMERICHOST;
    if ((flags & resolve_flags::numeric_service) != resolve_flags::none)
        hints |= AI_NUMERICSERV;
    if ((flags & resolve_flags::address_configured) != resolve_flags::none)
        hints |= AI_ADDRCONFIG;
    if ((flags & resolve_flags::v4_mapped) != resolve_flags::none)
        hints |= AI_V4MAPPED;
    if ((flags & resolve_flags::all_matching) != resolve_flags::none)
        hints |= AI_ALL;

    return hints;
}

inline int
posix_resolver_detail::flags_to_ni_flags(reverse_flags flags)
{
    int ni_flags = 0;

    if ((flags & reverse_flags::numeric_host) != reverse_flags::none)
        ni_flags |= NI_NUMERICHOST;
    if ((flags & reverse_flags::numeric_service) != reverse_flags::none)
        ni_flags |= NI_NUMERICSERV;
    if ((flags & reverse_flags::name_required) != reverse_flags::none)
        ni_flags |= NI_NAMEREQD;
    if ((flags & reverse_flags::datagram_service) != reverse_flags::none)
        ni_flags |= NI_DGRAM;

    return ni_flags;
}

inline std::vector<endpoint>
posix_resolver_detail::convert_results(struct addrinfo* ai)
{
    std::vector<endpoint> endpoints;
    endpoints.reserve(4); // Most lookups return 1-4 addresses

    for (auto* p = ai; p != nullptr; p = p->ai_next)
    {
        if (p->ai_family == AF_INET)
        {
            auto* addr = reinterpret_cast<sockaddr_in*>(p->ai_addr);
            endpoints.push_back(from_sockaddr_in(*addr));
        }
        else if (p->ai_family == AF_INET6)
        {
            auto* addr = reinterpret_cast<sockaddr_in6*>(p->ai_addr);
            endpoints.push_back(from_sockaddr_in6(*addr));
        }
    }

    return endpoints;
}

inline std::error_code
posix_resolver_detail::make_gai_error(int gai_err, int sys_errno)
{
    // Map GAI errors to appropriate generic error codes
    switch (gai_err)
    {
    case EAI_AGAIN:
        // Temporary failure - try again later
        return std::error_code(
            static_cast<int>(std::errc::resource_unavailable_try_again),
            std::generic_category());

    case EAI_BADFLAGS:
        // Invalid flags
        return std::error_code(
            static_cast<int>(std::errc::invalid_argument),
            std::generic_category());

    case EAI_FAIL:
        // Non-recoverable failure
        return std::error_code(
            static_cast<int>(std::errc::io_error), std::generic_category());

    case EAI_FAMILY:
        // Address family not supported
        return std::error_code(
            static_cast<int>(std::errc::address_family_not_supported),
            std::generic_category());

    case EAI_MEMORY:
        // Memory allocation failure
        return std::error_code(
            static_cast<int>(std::errc::not_enough_memory),
            std::generic_category());

    case EAI_NONAME:
        // Host or service not found
        return std::error_code(
            static_cast<int>(std::errc::no_such_device_or_address),
            std::generic_category());

    case EAI_SERVICE:
        // Service not supported for socket type
        return std::error_code(
            static_cast<int>(std::errc::invalid_argument),
            std::generic_category());

    case EAI_SOCKTYPE:
        // Socket type not supported
        return std::error_code(
            static_cast<int>(std::errc::not_supported),
            std::generic_category());

    case EAI_SYSTEM:
        // System error - use errno captured on the worker thread
        if (sys_errno != 0)
            return std::error_code(sys_errno, std::generic_category());
        return std::error_code(
            static_cast<int>(std::errc::io_error), std::generic_category());

    default:
        // Unknown error
        return std::error_code(
            static_cast<int>(std::errc::io_error), std::generic_category());
    }
}

// posix_resolver

inline posix_resolver::posix_resolver(posix_resolver_service& svc) noexcept
    : svc_(svc)
{
}

// posix_resolver::resolve_op implementation

inline void
posix_resolver::resolve_op::reset() noexcept
{
    host.clear();
    service.clear();
    flags = resolve_flags::none;
    free_results();
    gai_error = 0;
    sys_errno = 0;
    cancelled.store(false, std::memory_order_relaxed);
    stop_cb.reset();
    ec_out = nullptr;
}

inline void
posix_resolver::resolve_op::operator()()
{
    stop_cb.reset(); // Disconnect stop callback

    bool const was_cancelled = cancelled.load(std::memory_order_acquire);

    if (ec_out)
    {
        if (was_cancelled)
            *ec_out = capy::error::canceled;
        else if (gai_error != 0)
            *ec_out = posix_resolver_detail::make_gai_error(
                gai_error, sys_errno);
        else
            *ec_out = {}; // Clear on success
    }

    // Hold the keepalive across the dispatch: it may be the last
    // reference to the implementation this op is embedded in.
    auto prevent_destroy = std::move(object_ref_);
    auto c               = std::move(cont);
    auto e               = ex;
    svc->work_finished();
    dispatch_coro(e, std::move(c)).resume();
}

inline void
posix_resolver::resolve_op::destroy()
{
    // Copied first: the abandon may unwind the frame at once, destroying
    // the resolver, and with it this op.
    auto* s = svc;
    destroy_awaiting();
    s->work_finished();
}

// posix_resolver::reverse_resolve_op implementation

inline void
posix_resolver::reverse_resolve_op::reset() noexcept
{
    ep         = endpoint{};
    flags      = reverse_flags::none;
    host[0]    = '\0';
    service[0] = '\0';
    gai_error  = 0;
    sys_errno  = 0;
    cancelled.store(false, std::memory_order_relaxed);
    stop_cb.reset();
    ec_out = nullptr;
}

inline void
posix_resolver::reverse_resolve_op::operator()()
{
    stop_cb.reset(); // Disconnect stop callback

    bool const was_cancelled = cancelled.load(std::memory_order_acquire);

    if (ec_out)
    {
        if (was_cancelled)
            *ec_out = capy::error::canceled;
        else if (gai_error != 0)
            *ec_out = posix_resolver_detail::make_gai_error(
                gai_error, sys_errno);
        else
            *ec_out = {}; // Clear on success
    }

    // Hold the keepalive across the dispatch: it may be the last
    // reference to the implementation this op is embedded in.
    auto prevent_destroy = std::move(object_ref_);
    auto c               = std::move(cont);
    auto e               = ex;
    svc->work_finished();
    dispatch_coro(e, std::move(c)).resume();
}

inline void
posix_resolver::reverse_resolve_op::destroy()
{
    // Copied first: the abandon may unwind the frame at once, destroying
    // the resolver, and with it this op.
    auto* s = svc;
    destroy_awaiting();
    s->work_finished();
}

// posix_resolver implementation

inline std::coroutine_handle<>
posix_resolver::resolve(
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    std::string_view host,
    std::string_view service,
    resolve_flags flags,
    std::stop_token token,
    std::error_code* ec,
    void** record)
{
    if (svc_.resolver_unavailable())
    {
        *ec = std::make_error_code(std::errc::operation_not_supported);
        return dispatch_coro(ex, std::move(cont));
    }

    auto& op = acquire_op(resolves_);
    op.reset();
    op.cont    = std::move(cont);
    op.ex      = ex;
    op.ec_out  = ec;
    op.host    = host;
    op.service = service;
    op.flags   = flags;
    op.start(token);

    // Keep this context alive while resolution is pending
    op.svc = &svc_;
    svc_.work_started();

    // Prevent impl destruction while work is in flight
    op.object_ref_   = detail::object_ref(this);
    op.work.op       = &op;
    op.work.func_    = &posix_resolver::do_resolve_work;
    op.work.destroy_ = &posix_resolver::destroy_resolve_work;
    // Before the post: the lookup may complete on a pool thread at once.
    *record = &op;
    if (auto pec = svc_.pool().post(&op.work))
    {
        // The pool is shutting down, or the system refused it a thread.
        // Nothing of this resolve went cross-thread, so it answers here
        // like the no-resolver exit above rather than through a
        // completion the scheduler has to carry back.
        *record = nullptr;
        op.object_ref_.reset();
        op.stop_cb.reset();
        svc_.work_finished();
        *ec    = pec;
        auto c = std::move(op.cont);
        release_op(resolves_, op);
        return dispatch_coro(ex, std::move(c));
    }
    return std::noop_coroutine();
}

inline std::coroutine_handle<>
posix_resolver::reverse_resolve(
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    endpoint const& ep,
    reverse_flags flags,
    std::stop_token token,
    std::error_code* ec,
    void** record)
{
    if (svc_.resolver_unavailable())
    {
        *ec = std::make_error_code(std::errc::operation_not_supported);
        return dispatch_coro(ex, std::move(cont));
    }

    auto& op = acquire_op(reverses_);
    op.reset();
    op.cont   = std::move(cont);
    op.ex     = ex;
    op.ec_out = ec;
    op.ep     = ep;
    op.flags  = flags;
    op.start(token);

    // Keep this context alive while resolution is pending
    op.svc = &svc_;
    svc_.work_started();

    // Prevent impl destruction while work is in flight
    op.object_ref_   = detail::object_ref(this);
    op.work.op       = &op;
    op.work.func_    = &posix_resolver::do_reverse_resolve_work;
    op.work.destroy_ = &posix_resolver::destroy_reverse_resolve_work;
    // Before the post: the lookup may complete on a pool thread at once.
    *record = &op;
    if (auto pec = svc_.pool().post(&op.work))
    {
        // The pool is shutting down, or the system refused it a thread.
        // Nothing of this resolve went cross-thread, so it answers here
        // like the no-resolver exit above rather than through a
        // completion the scheduler has to carry back.
        *record = nullptr;
        op.object_ref_.reset();
        op.stop_cb.reset();
        svc_.work_finished();
        *ec    = pec;
        auto c = std::move(op.cont);
        release_op(reverses_, op);
        return dispatch_coro(ex, std::move(c));
    }
    return std::noop_coroutine();
}

inline std::vector<endpoint>
posix_resolver::take_results(void* record)
{
    auto& op = *static_cast<resolve_op*>(record);
    // The record goes back whether or not the conversion throws, after
    // the list is freed.
    struct releaser
    {
        posix_resolver& self;
        resolve_op& op;
        ~releaser()
        {
            self.release_op(self.resolves_, op);
        }
    } const release{*this, op};
    std::unique_ptr<addrinfo, void (*)(addrinfo*)> ai(
        std::exchange(op.results, nullptr), &::freeaddrinfo);
    if (!ai)
        return {};
    return posix_resolver_detail::convert_results(ai.get());
}

inline void
posix_resolver::drop_results(void* record) noexcept
{
    auto& op = *static_cast<resolve_op*>(record);
    op.free_results();
    release_op(resolves_, op);
}

inline endpoint_name
posix_resolver::take_name(void* record)
{
    auto& op = *static_cast<reverse_resolve_op*>(record);
    struct releaser
    {
        posix_resolver& self;
        reverse_resolve_op& op;
        ~releaser()
        {
            self.release_op(self.reverses_, op);
        }
    } const release{*this, op};
    return endpoint_name{op.host, op.service};
}

inline void
posix_resolver::drop_name(void* record) noexcept
{
    release_op(reverses_, *static_cast<reverse_resolve_op*>(record));
}

inline void
posix_resolver::cancel() noexcept
{
    std::lock_guard<std::mutex> lock(cache_mutex_);
    resolves_.for_each([](auto& op) { op.request_cancel(); });
    reverses_.for_each([](auto& op) { op.request_cancel(); });
}

inline void
posix_resolver::do_resolve_work(pool_work_item* w) noexcept
{
    auto& op = *static_cast<pool_op<resolve_op>*>(w)->op;

    struct addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = posix_resolver_detail::flags_to_hints(op.flags);

    // A lookup cancelled while it waited in the queue never blocks the
    // pool on the lookup itself.
    struct addrinfo* ai = nullptr;
    int result          = EAI_AGAIN;
    if (!op.cancelled.load(std::memory_order_acquire))
        result = ::getaddrinfo(
            op.host.empty() ? nullptr : op.host.c_str(),
            op.service.empty() ? nullptr : op.service.c_str(), &hints, &ai);
    int saved_err = (result == EAI_SYSTEM) ? errno : 0;

    if (!op.cancelled.load(std::memory_order_acquire))
    {
        if (result == 0 && ai)
        {
            op.results   = std::exchange(ai, nullptr);
            op.gai_error = 0;
            op.sys_errno = 0;
        }
        else
        {
            op.gai_error = result;
            op.sys_errno = saved_err;
        }
    }

    if (ai)
        ::freeaddrinfo(ai);

    // The op's keepalive holds the implementation it lives in while the
    // completion waits in the scheduler's queue. Nothing may touch the
    // op after the post.
    op.svc->post(&op);
}

inline void
posix_resolver::do_reverse_resolve_work(pool_work_item* w) noexcept
{
    auto& op = *static_cast<pool_op<reverse_resolve_op>*>(w)->op;

    sockaddr_storage ss{};
    socklen_t ss_len;

    if (op.ep.is_v4())
    {
        auto sa = to_sockaddr_in(op.ep);
        std::memcpy(&ss, &sa, sizeof(sa));
        ss_len = sizeof(sockaddr_in);
    }
    else
    {
        auto sa = to_sockaddr_in6(op.ep);
        std::memcpy(&ss, &sa, sizeof(sa));
        ss_len = sizeof(sockaddr_in6);
    }

    int result = EAI_AGAIN;
    if (!op.cancelled.load(std::memory_order_acquire))
        result = ::getnameinfo(
            reinterpret_cast<sockaddr*>(&ss), ss_len, op.host, sizeof(op.host),
            op.service, sizeof(op.service),
            posix_resolver_detail::flags_to_ni_flags(op.flags));
    int saved_err = (result == EAI_SYSTEM) ? errno : 0;

    if (!op.cancelled.load(std::memory_order_acquire))
    {
        if (result == 0)
        {
            op.gai_error = 0;
            op.sys_errno = 0;
        }
        else
        {
            op.gai_error = result;
            op.sys_errno = saved_err;
        }
    }

    // The op's keepalive holds the implementation it lives in while the
    // completion waits in the scheduler's queue. Nothing may touch the
    // op after the post.
    op.svc->post(&op);
}

inline void
posix_resolver::destroy_resolve_work(pool_work_item* w) noexcept
{
    static_cast<pool_op<resolve_op>*>(w)->op->destroy();
}

inline void
posix_resolver::destroy_reverse_resolve_work(pool_work_item* w) noexcept
{
    static_cast<pool_op<reverse_resolve_op>*>(w)->op->destroy();
}

// posix_resolver_service implementation

inline void
posix_resolver_service::shutdown()
{
    // See uring_socket_service_base::shutdown(): snapshot under an
    // acquired reference, cancel without the pool lock held; shutdown()
    // sets shutting-down and takes the snapshot in one critical
    // section, so a cancel that drops the last ref deletes rather than
    // recycles. The thread pool service shuts down separately via
    // execution_context ordering.
    std::vector<posix_resolver*> live;
    object_pool_.shutdown(
        [&](posix_resolver* r)
        {
            acquire(r);
            live.push_back(r);
        });
    for (auto* r : live)
    {
        r->cancel();
        release(r);
    }
}

inline io_object::implementation*
posix_resolver_service::construct()
{
    return object_pool_.acquire(*this);
}

inline void
posix_resolver_service::post(scheduler_op* op)
{
    sched_->post(op);
}

inline void
posix_resolver::retire() noexcept
{
    svc_.object_pool_.recycle(this);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RESOLVER_SERVICE_HPP
