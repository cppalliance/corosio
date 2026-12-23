//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/native/detail/iocp/win_resolver.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/detail/thread_pool.hpp>

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace boost::corosio::detail {

/** Windows IOCP resolver management service.

    This service owns all resolver implementations and coordinates their
    lifecycle. It provides:

    - Resolver implementation allocation and deallocation
    - Async DNS resolution via GetAddrInfoExW
    - Graceful shutdown - destroys all implementations when io_context stops

    @par Thread Safety
    All public member functions are thread-safe.

    @note Only available on Windows platforms with _WIN32_WINNT >= 0x0602.
*/
BOOST_COROSIO_MSVC_WARNING_PUSH
// 4251: std::/detail:: members; 4275: non-exported win_wsa_init base
BOOST_COROSIO_MSVC_WARNING_DISABLE(4251 4275)
class BOOST_COROSIO_DECL win_resolver_service final
    : private win_wsa_init
    , public capy::execution_context::service
    , public io_object::io_service
{
    friend class win_resolver;

public:
    using key_type = win_resolver_service;

    inline io_object::implementation* construct() override;

    void destroy(io_object::implementation* p) override
    {
        auto& impl = static_cast<win_resolver&>(*p);
        impl.cancel();
        release(&impl);
    }

    /** Construct the resolver service.

        @param ctx Reference to the owning execution_context.
    */
    inline explicit win_resolver_service(capy::execution_context& ctx);

    /** Destroy the resolver service. */
    inline ~win_resolver_service();

    win_resolver_service(win_resolver_service const&)            = delete;
    win_resolver_service& operator=(win_resolver_service const&) = delete;

    /** Shut down the service. */
    inline void shutdown() override;

    /** Post an operation for completion. */
    inline void post(overlapped_op* op);

    /** Notify scheduler of pending I/O work. */
    inline void work_started() noexcept;

    /** Notify scheduler that I/O work completed. */
    inline void work_finished() noexcept;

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

private:
    friend struct resolve_op;

    scheduler& sched_;
    thread_pool_ref pool_;
    object_pool<win_resolver> impls_;

    // GetAddrInfoExW callbacks not yet returned. Each holds a keepalive
    // on its impl, so shutdown() waits for them before the pool can be
    // destroyed under them.
    std::atomic<std::size_t> callbacks_pending_{0};
};
BOOST_COROSIO_MSVC_WARNING_POP

namespace resolver_detail {

// Convert narrow string to wide string
inline std::wstring
to_wide(std::string_view s)
{
    if (s.empty())
        return {};

    int len = ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);

    if (len <= 0)
        return {};

    std::wstring result(static_cast<std::size_t>(len), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), result.data(), len);

    return result;
}

// Convert resolve_flags to ADDRINFOEXW hints
inline int
flags_to_hints(resolve_flags flags)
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

// Convert reverse_flags to getnameinfo NI_* flags
inline int
flags_to_ni_flags(reverse_flags flags)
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

// Convert wide string to UTF-8 string
inline std::string
from_wide(std::wstring_view s)
{
    if (s.empty())
        return {};

    int len = ::WideCharToMultiByte(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr,
        nullptr);

    if (len <= 0)
        return {};

    std::string result(static_cast<std::size_t>(len), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), result.data(), len,
        nullptr, nullptr);

    return result;
}

// Convert ADDRINFOEXW results to endpoints
inline std::vector<endpoint>
convert_results(ADDRINFOEXW* ai)
{
    std::vector<endpoint> endpoints;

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

} // namespace resolver_detail

// resolve_op

inline void CALLBACK
resolve_op::completion(DWORD dwError, DWORD /*bytes*/, OVERLAPPED* ov)
{
    auto* op = static_cast<resolve_op*>(ov);

    // Posting may free the impl svc_ is read through.
    auto& svc = op->impl->svc_;

    {
        // The post below can be drained and the win_resolver recycled
        // or freed before this returns, and Windows owns the OVERLAPPED
        // embedded in it until then.
        detail::object_ref keepalive(op->impl);

        op->dwError = dwError;

        // The handle dies with this callback's entry; a racing cancel()
        // must not reach one Windows has already reclaimed.
        {
            std::lock_guard<win_mutex> lock(op->impl->mutex_);
            op->cancel_handle = nullptr;
        }

        // The initiation credit rides with the op and is released where
        // it is consumed, as on POSIX; releasing it here would let the
        // count reach zero with the op still queued.
        svc.post(op);
    }

    // Last touch: once this reaches zero shutdown() may let the pool go.
    svc.callbacks_pending_.fetch_sub(1, std::memory_order_release);
}

inline resolve_op::resolve_op() noexcept : overlapped_op(&do_complete)
{
    cancel_func_ = &do_cancel_impl;
}

inline void
resolve_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<resolve_op*>(base);
    op->impl->cancel_lookup(*op);
}

inline void
resolve_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<resolve_op*>(base);

    // Dropping the keepalive below may free the impl svc_ is read through.
    auto& svc = op->impl->svc_;

    if (!owner)
    {
        op->free_results();
        // The abandon may unwind the frame at once, destroying the
        // implementation this op is embedded in, so nothing may touch
        // it afterwards.
        op->destroy_awaiting();
        svc.work_finished();
        return;
    }

    op->stop_cb.reset();

    // Hold the keepalive across the dispatch: it may be the last
    // reference to the implementation this op is embedded in.
    auto prevent_destroy = std::move(op->object_ref_);
    auto c               = std::move(op->cont);
    auto e               = op->ex;

    bool const is_cancelled = op->cancelled.load(std::memory_order_acquire);

    if (op->ec_out)
    {
        if (is_cancelled)
            *op->ec_out = capy::error::canceled;
        else if (op->dwError != 0)
            *op->ec_out = make_err(op->dwError);
        else
            *op->ec_out = {};
    }

    // A successful list is kept for the awaiter's take_results().
    if (is_cancelled || op->dwError != 0)
        op->free_results();

    svc.work_finished();
    dispatch_coro(e, std::move(c)).resume();
}

// reverse_resolve_op

inline reverse_resolve_op::reverse_resolve_op() noexcept
    : overlapped_op(&do_complete)
{
}

inline void
reverse_resolve_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<reverse_resolve_op*>(base);

    // Cached before the keepalive drops: see resolve_op::do_complete.
    auto& svc = op->impl->svc_;

    if (!owner)
    {
        // The abandon may unwind the frame at once, destroying the
        // implementation this op is embedded in, so nothing may touch
        // it afterwards.
        op->destroy_awaiting();
        svc.work_finished();
        return;
    }

    op->stop_cb.reset();

    if (op->ec_out)
    {
        if (op->cancelled.load(std::memory_order_acquire))
            *op->ec_out = capy::error::canceled;
        else if (op->gai_error != 0)
            *op->ec_out = make_err(static_cast<DWORD>(op->gai_error));
        else
            *op->ec_out = {};
    }

    // Hold the keepalive across the dispatch: it may be the last
    // reference to the implementation this op is embedded in.
    auto prevent_destroy = std::move(op->object_ref_);
    auto c               = std::move(op->cont);
    auto e               = op->ex;
    svc.work_finished();
    dispatch_coro(e, std::move(c)).resume();
}

// win_resolver

inline win_resolver::win_resolver(win_resolver_service& svc) noexcept
    : svc_(svc)
{
}

inline std::coroutine_handle<>
win_resolver::resolve(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    std::string_view host,
    std::string_view service,
    resolve_flags flags,
    std::stop_token token,
    std::error_code* ec,
    void** record)
{
    auto& op = acquire_op(resolves_);
    op.reset();
    // GetAddrInfoExW writes a new list over the pointer.
    op.free_results();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.impl      = this;
    op.host      = host;
    op.service   = service;
    op.host_w    = resolver_detail::to_wide(host);
    op.service_w = resolver_detail::to_wide(service);
    op.start(token);

    op.hints             = ADDRINFOEXW{};
    op.hints.ai_family   = AF_UNSPEC;
    op.hints.ai_socktype = SOCK_STREAM;
    op.hints.ai_flags    = resolver_detail::flags_to_hints(flags);

    // Keep io_context alive while resolution is pending
    auto& svc = svc_;
    svc.work_started();

    // Prevent impl destruction while the async resolve is in flight and
    // its completion waits in the scheduler queue: the op lives in this
    // win_resolver, which teardown may otherwise free before the queued
    // completion drains. Mirrors the reverse path's keepalive.
    op.object_ref_ = detail::object_ref(this);

    // Before the lookup starts: its callback may complete it at once.
    *record = &op;

    // Under the lock: the handle written here and the callback that
    // retires it must not interleave.
    int result;
    HANDLE late_cancel = nullptr;
    {
        std::lock_guard<win_mutex> lock(mutex_);
        op.cancel_handle = nullptr;

        svc.callbacks_pending_.fetch_add(1, std::memory_order_relaxed);
        result = ::GetAddrInfoExW(
            op.host_w.empty() ? nullptr : op.host_w.c_str(),
            op.service_w.empty() ? nullptr : op.service_w.c_str(), NS_DNS,
            nullptr, &op.hints, &op.results, nullptr, &op,
            &resolve_op::completion, &op.cancel_handle);

        // No callback runs on synchronous completion.
        if (result != WSA_IO_PENDING)
        {
            op.cancel_handle = nullptr;
            svc.callbacks_pending_.fetch_sub(1, std::memory_order_relaxed);
        }
        // A stop before the lookup was issued found no handle to cancel.
        // Claimed under the lock: once it is released the callback may
        // complete the op and recycle this impl.
        else if (op.cancelled.load(std::memory_order_acquire))
        {
            late_cancel      = op.cancel_handle;
            op.cancel_handle = nullptr;
        }
    }

    if (late_cancel)
    {
        ::GetAddrInfoExCancel(&late_cancel);
        return std::noop_coroutine();
    }

    if (result != WSA_IO_PENDING)
    {
        // Completed synchronously - callback won't be invoked
        if (result == 0)
        {
            op.dwError = 0;
        }
        else
        {
            op.dwError = static_cast<DWORD>(result);
        }

        // Post only, as above; svc_ is read through this, which the post
        // may free.
        svc.post(&op);
    }
    // completion is always posted to scheduler queue, never inline.
    return std::noop_coroutine();
}

inline std::coroutine_handle<>
win_resolver::reverse_resolve(
    capy::coro_chain&& cont,
    capy::executor_ref d,
    endpoint const& ep,
    reverse_flags flags,
    std::stop_token token,
    std::error_code* ec,
    void** record)
{
    auto& op = acquire_op(reverses_);
    op.reset();
    op.cont   = std::move(cont);
    op.ex     = d;
    op.ec_out = ec;
    op.impl   = this;
    op.ep     = ep;
    op.flags  = flags;
    op.start(token);

    // Keep io_context alive while resolution is pending
    svc_.work_started();

    // Prevent impl destruction while work is in flight
    op.object_ref_   = detail::object_ref(this);
    op.work.op       = &op;
    op.work.func_    = &win_resolver::do_reverse_resolve_work;
    op.work.destroy_ = &win_resolver::destroy_reverse_resolve_work;
    // Before the post: the lookup may complete on a pool thread at once.
    *record = &op;
    if (auto pec = svc_.pool().post(&op.work))
    {
        // The pool is shutting down, or the system refused it a thread.
        // Nothing of this resolve went cross-thread, so it answers here
        // rather than through a completion the scheduler has to carry
        // back.
        *record = nullptr;
        op.object_ref_.reset();
        op.stop_cb.reset();
        svc_.work_finished();
        *ec    = pec;
        auto c = std::move(op.cont);
        release_op(reverses_, op);
        return dispatch_coro(d, std::move(c));
    }
    // The work the pool took completes on its own thread and is always
    // posted to the scheduler queue, never inline.
    return std::noop_coroutine();
}

inline void
win_resolver::cancel() noexcept
{
    resolves_.for_each([this](resolve_op& op) {
        op.request_cancel();
        cancel_lookup(op);
    });
    reverses_.for_each([](reverse_resolve_op& op) { op.request_cancel(); });
}

inline void
win_resolver::cancel_lookup(resolve_op& op) noexcept
{
    // Whoever claims the handle owns it: the callback retires it on
    // entry, and a claim consumes it, so neither a racing callback nor a
    // second cancel() reaches one Windows has reclaimed.
    HANDLE h = nullptr;
    {
        std::lock_guard<win_mutex> lock(mutex_);
        h                = op.cancel_handle;
        op.cancel_handle = nullptr;
    }

    // Outside the lock: GetAddrInfoExCancel can wait on the completion
    // routine, which takes that same lock.
    if (h)
        ::GetAddrInfoExCancel(&h);
}

inline std::vector<endpoint>
win_resolver::take_results(void* record)
{
    auto& op = *static_cast<resolve_op*>(record);
    // The record goes back whether or not the conversion throws, after
    // the list is freed.
    struct releaser
    {
        win_resolver& self;
        resolve_op& op;
        ~releaser()
        {
            self.release_op(self.resolves_, op);
        }
    } const release{*this, op};
    std::unique_ptr<ADDRINFOEXW, decltype(&::FreeAddrInfoExW)> ai(
        std::exchange(op.results, nullptr), &::FreeAddrInfoExW);
    if (!ai)
        return {};
    return resolver_detail::convert_results(ai.get());
}

inline void
win_resolver::drop_results(void* record) noexcept
{
    auto& op = *static_cast<resolve_op*>(record);
    op.free_results();
    release_op(resolves_, op);
}

inline endpoint_name
win_resolver::take_name(void* record)
{
    auto& op = *static_cast<reverse_resolve_op*>(record);
    struct releaser
    {
        win_resolver& self;
        reverse_resolve_op& op;
        ~releaser()
        {
            self.release_op(self.reverses_, op);
        }
    } const release{*this, op};
    return endpoint_name{
        resolver_detail::from_wide(op.host),
        resolver_detail::from_wide(op.service)};
}

inline void
win_resolver::drop_name(void* record) noexcept
{
    release_op(reverses_, *static_cast<reverse_resolve_op*>(record));
}

inline void
win_resolver::do_reverse_resolve_work(pool_work_item* w) noexcept
{
    auto& op = *static_cast<reverse_pool_op*>(w)->op;

    sockaddr_storage ss{};
    int ss_len;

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

    int result = ::GetNameInfoW(
        reinterpret_cast<sockaddr*>(&ss), ss_len, op.host, NI_MAXHOST,
        op.service, NI_MAXSERV, resolver_detail::flags_to_ni_flags(op.flags));

    if (!op.cancelled.load(std::memory_order_acquire))
        op.gai_error = result;

    // The op's keepalive holds the implementation it lives in while the
    // completion waits in the scheduler's queue. Nothing may touch the
    // op after the post; the initiation credit is released where the
    // op is consumed.
    op.impl->svc_.post(&op);
}

inline void
win_resolver::destroy_reverse_resolve_work(pool_work_item* w) noexcept
{
    static_cast<reverse_pool_op*>(w)->op->destroy();
}

// win_resolver_service

inline win_resolver_service::win_resolver_service(
    capy::execution_context& ctx)
    : sched_(get_scheduler(ctx))
    , pool_(ctx)
{
}

inline win_resolver_service::~win_resolver_service() {}

inline void
win_resolver_service::shutdown()
{
    // Snapshot live impls under an acquired reference, then cancel
    // without the pool lock held. shutdown() sets shutting-down and
    // takes the snapshot in one critical section, so each cancel's own
    // release (if it drops the last ref) deletes rather than recycles.
    // In-flight resolves hold their own object_ref_, so each resolver
    // stays alive while its completion (GetAddrInfoExW callback or pool
    // thread) drains. The thread pool service shuts down separately via
    // execution_context service ordering.
    std::vector<win_resolver*> live;
    impls_.shutdown(
        [&](win_resolver* r)
        {
            acquire(r);
            live.push_back(r);
        });
    for (auto* r : live)
    {
        r->cancel();
        release(r);
    }

    // Every pending lookup was cancelled above or is already inside its
    // callback, so this wait is short. Without it a callback's keepalive
    // could outlive impls_ and release into a destroyed pool.
    while (callbacks_pending_.load(std::memory_order_acquire) != 0)
        std::this_thread::yield();
}

inline io_object::implementation*
win_resolver_service::construct()
{
    return impls_.acquire(*this);
}

inline void
win_resolver::retire() noexcept
{
    svc_.impls_.recycle(this);
}

inline void
win_resolver_service::post(overlapped_op* op)
{
    sched_.post(op);
}

inline void
win_resolver_service::work_started() noexcept
{
    sched_.work_started();
}

inline void
win_resolver_service::work_finished() noexcept
{
    sched_.work_finished();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_RESOLVER_SERVICE_HPP
