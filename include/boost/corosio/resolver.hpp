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

#ifndef BOOST_COROSIO_RESOLVER_HPP
#define BOOST_COROSIO_RESOLVER_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/concept/executor.hpp>

#include <system_error>

#include <cassert>
#include <concepts>
#include <boost/capy/ex/coro_chain.hpp>

#include <coroutine>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include <type_traits>
#include <utility>

namespace boost::corosio {

/** Bitmask flags for resolver queries.

    These flags correspond to the hints parameter of `getaddrinfo`.
*/
enum class resolve_flags : unsigned int
{
    /// No flags.
    none = 0,

    /// Indicate that returned endpoint is intended for use as a locally
    /// bound socket endpoint.
    passive = 0x01,

    /// Host name should be treated as a numeric string defining an IPv4
    /// or IPv6 address and no name resolution should be attempted.
    numeric_host = 0x04,

    /// Service name should be treated as a numeric string defining a port
    /// number and no name resolution should be attempted.
    numeric_service = 0x08,

    /// Only return IPv4 addresses if a non-loopback IPv4 address is
    /// configured for the system. Only return IPv6 addresses if a
    /// non-loopback IPv6 address is configured for the system.
    address_configured = 0x20,

    /// If the query protocol family is specified as IPv6, return
    /// IPv4-mapped IPv6 addresses on finding no IPv6 addresses.
    v4_mapped = 0x800,

    /// If used with v4_mapped, return all matching IPv6 and IPv4 addresses.
    all_matching = 0x100
};

/** Combine two `resolve_flags`. */
inline resolve_flags
operator|(resolve_flags a, resolve_flags b) noexcept
{
    return static_cast<resolve_flags>(
        static_cast<unsigned int>(a) | static_cast<unsigned int>(b));
}

/** Combine two `resolve_flags`. */
inline resolve_flags&
operator|=(resolve_flags& a, resolve_flags b) noexcept
{
    a = a | b;
    return a;
}

/** Intersect two `resolve_flags`. */
inline resolve_flags
operator&(resolve_flags a, resolve_flags b) noexcept
{
    return static_cast<resolve_flags>(
        static_cast<unsigned int>(a) & static_cast<unsigned int>(b));
}

/** Intersect two `resolve_flags`. */
inline resolve_flags&
operator&=(resolve_flags& a, resolve_flags b) noexcept
{
    a = a & b;
    return a;
}

/** Bitmask flags for reverse resolver queries.

    These flags correspond to the flags parameter of `getnameinfo`.
*/
enum class reverse_flags : unsigned int
{
    /// No flags.
    none = 0,

    /// Return the numeric form of the hostname instead of its name.
    numeric_host = 0x01,

    /// Return the numeric form of the service name instead of its name.
    numeric_service = 0x02,

    /// Return an error if the hostname cannot be resolved.
    name_required = 0x04,

    /// Lookup for datagram (UDP) service instead of stream (TCP).
    datagram_service = 0x08
};

/** Combine two `reverse_flags`. */
inline reverse_flags
operator|(reverse_flags a, reverse_flags b) noexcept
{
    return static_cast<reverse_flags>(
        static_cast<unsigned int>(a) | static_cast<unsigned int>(b));
}

/** Combine two `reverse_flags`. */
inline reverse_flags&
operator|=(reverse_flags& a, reverse_flags b) noexcept
{
    a = a | b;
    return a;
}

/** Intersect two `reverse_flags`. */
inline reverse_flags
operator&(reverse_flags a, reverse_flags b) noexcept
{
    return static_cast<reverse_flags>(
        static_cast<unsigned int>(a) & static_cast<unsigned int>(b));
}

/** Intersect two `reverse_flags`. */
inline reverse_flags&
operator&=(reverse_flags& a, reverse_flags b) noexcept
{
    a = a & b;
    return a;
}

/** The name of an endpoint.

    Reverse resolution translates an endpoint into its symbolic
    spelling: the host name and the service name. Both fields carry
    resolved data; the endpoint they name is the one the caller
    passed to `resolve`.
*/
struct endpoint_name
{
    /// The resolved host name.
    std::string host_name;

    /// The resolved service name.
    std::string service_name;
};

/** Resolves host names and services to endpoints, from a coroutine.

    This class provides asynchronous DNS resolution operations that return
    awaitable types. Each operation participates in the affine awaitable
    protocol. It resumes the awaiting coroutine through that coroutine's
    executor, not through the executor of the context that owns the
    resolver.

    @par Exception Safety
    The results are built when the awaiting coroutine resumes, so a
    lookup whose results cannot be stored throws `std::bad_alloc` from
    the `co_await`.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. Any number of forward and reverse
    resolves may be in flight at once, each with its own result.

    @par Semantics
    Wraps platform DNS resolution (`getaddrinfo`/`getnameinfo`).
    Operations dispatch to OS resolver APIs via the `io_context`
    thread pool.

    On POSIX a lookup blocks one pool thread until the system resolver
    answers, and cancellation cannot interrupt it. A cancelled or
    timed-out resolve completes when that lookup returns. Other
    resolves and file I/O queue behind it while every pool thread is
    busy. The pool has one thread unless
    @ref io_context_options::thread_pool_size says otherwise, so a
    single slow lookup (say, of a peer-supplied host name) stalls them
    all. Size the pool for the lookups that may be outstanding at
    once. A lookup cancelled while it is still queued never runs.

    An empty host with a service resolves to the loopback address, or
    to the wildcard address with `resolve_flags::passive`. A lookup
    with neither a host nor a service fails. With
    `resolve_flags::numeric_host` the host is parsed by the system,
    which on many platforms also accepts shorthand such as `127.1` or
    `0x7f.1`. Use `make_ip_address` to accept only the standard
    textual forms.

    @par Example
    @par !example resolver
*/
class BOOST_COROSIO_DECL resolver : public io_object
{
    struct resolve_awaitable
        : detail::value_op_base<resolve_awaitable, std::vector<endpoint>>
    {
    private:
        friend resolver;

        resolve_awaitable(
            resolver& r,
            std::string_view host,
            std::string_view service,
            resolve_flags flags)
            : r_(r)
            , host_(host)
            , service_(service)
            , flags_(flags)
        {
        }

        friend detail::value_op_base<resolve_awaitable, std::vector<endpoint>>;
        resolver& r_;
        std::string host_;
        std::string service_;
        resolve_flags flags_;
        mutable void* record_ = nullptr;

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return r_.get().resolve(
                std::move(cont), ex, host_, service_, flags_, token, &ec_,
                &record_);
        }

    public:
        // The lookup's results are converted here, where running out of
        // memory reaches the awaiter.
        [[nodiscard]] capy::results<std::vector<endpoint>> await_resume() const
        {
            r_.take_results(record_, this->ec_, this->value_);
            return {this->ec_, std::move(this->value_)};
        }
    };

    struct resolve_host_awaitable
        : detail::value_op_base<resolve_host_awaitable, std::vector<endpoint>>
    {
    private:
        friend resolver;

        resolve_host_awaitable(
            resolver& r, std::string_view host, resolve_flags flags)
            : r_(r)
            , host_(host)
            , flags_(flags)
        {
        }

        friend detail::
            value_op_base<resolve_host_awaitable, std::vector<endpoint>>;
        resolver& r_;
        std::string host_;
        resolve_flags flags_;
        mutable void* record_ = nullptr;

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            // An empty service reaches the system resolver as null,
            // which is the host-only query
            return r_.get().resolve(
                std::move(cont), ex, host_, {}, flags_, token, &ec_, &record_);
        }

    public:
        // Shadows the base: the endpoint result is reshaped into
        // the honest address list
        [[nodiscard]] capy::results<std::vector<ip_address>>
        await_resume() const
        {
            r_.take_results(record_, ec_, value_);
            std::vector<ip_address> addrs;
            addrs.reserve(value_.size());
            for (auto const& entry : value_)
            {
                auto a         = entry.address();
                bool duplicate = false;
                for (auto const& seen : addrs)
                {
                    if (seen == a)
                    {
                        duplicate = true;
                        break;
                    }
                }
                // The same address can come back more than once
                // (mixed name sources, repeated records); each
                // address is reported once
                if (!duplicate)
                    addrs.push_back(a);
            }
            return {ec_, std::move(addrs)};
        }
    };

    struct reverse_resolve_awaitable
        : detail::value_op_base<reverse_resolve_awaitable, endpoint_name>
    {
    private:
        friend resolver;

        reverse_resolve_awaitable(
            resolver& r, endpoint const& ep, reverse_flags flags) noexcept
            : r_(r)
            , ep_(ep)
            , flags_(flags)
        {
        }

        friend detail::value_op_base<reverse_resolve_awaitable, endpoint_name>;

        resolver& r_;
        endpoint ep_;
        reverse_flags flags_;
        mutable void* record_ = nullptr;

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return r_.get().reverse_resolve(
                std::move(cont), ex, ep_, flags_, token, &ec_, &record_);
        }

    public:
        // The lookup's results are converted here, where running out of
        // memory reaches the awaiter.
        [[nodiscard]] capy::results<endpoint_name> await_resume() const
        {
            r_.take_name(record_, this->ec_, this->value_);
            return {this->ec_, std::move(this->value_)};
        }
    };

public:
    /** Destructor.

        Cancels any pending operations.
    */
    ~resolver() override;

    /** Construct a resolver from an execution context.

        @param ctx The execution context that owns this resolver.
    */
    explicit resolver(capy::execution_context& ctx);

    /** Construct a resolver from an executor.

        The resolver is associated with the executor's context.

        @param ex The executor whose context owns the resolver.
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, resolver>) &&
        capy::Executor<Ex>
    explicit resolver(Ex const& ex) : resolver(ex.context())
    {
    }

    /** Move constructor.

        Transfers ownership of the resolver resources. After the move,
        @p other is in a moved-from state and may only be destroyed or
        assigned to.

        @param other The resolver to move from.

        @pre No awaitables returned by @p other's `resolve` methods
            exist.
        @pre The execution context associated with @p other must
            outlive this resolver.
    */
    resolver(resolver&& other) noexcept : io_object(std::move(other)) {}

    /** Move assignment operator.

        Destroys the current implementation and transfers ownership
        from @p other. After the move, @p other is in a moved-from
        state and may only be destroyed or assigned to.

        @param other The resolver to move from.

        @pre No awaitables returned by either `*this` or @p other's
            `resolve` methods exist.
        @pre The execution context associated with @p other must
            outlive this resolver.

        @return Reference to this resolver.
    */
    resolver& operator=(resolver&& other) noexcept
    {
        if (this != &other)
            h_ = std::move(other.h_);
        return *this;
    }

    /// Copy construction is disabled; the handle is uniquely owned.
    resolver(resolver const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    resolver& operator=(resolver const&) = delete;

    /** Initiate an asynchronous resolve operation.

        Resolves the host and service names into a list of endpoints.

        This resolver must outlive the returned awaitable.

        @param host A string identifying a location. May be a descriptive
            name or a numeric address string.

        @param service A string identifying the requested service. This may
            be a descriptive name or a numeric string corresponding to a
            port number.

        @return An awaitable that completes with
            `results<std::vector<endpoint>>`.

        @par Example
        @par !example forward_resolve
    */
    [[nodiscard]] auto resolve(std::string_view host, std::string_view service)
    {
        return resolve_awaitable(*this, host, service, resolve_flags::none);
    }

    /** Initiate an asynchronous host-only resolve operation.

        Resolves a host name into its addresses, with no service or
        port involved — the query `getaddrinfo` performs with a null
        service. Use this when the host and port travel separately,
        as they do in most configuration.

        Each address appears once in the result even when the query
        reports it more than once, and link-local results keep
        their zone.

        @param host The host name or numeric address string.

        @return An awaitable that completes with
            `results<std::vector<ip_address>>`.

        @par Example
        @par !example host_only_resolve
    */
    [[nodiscard]] auto resolve(std::string_view host)
    {
        return resolve_host_awaitable(*this, host, resolve_flags::none);
    }

    /** Initiate an asynchronous host-only resolve operation with flags.

        @param host The host name or numeric address string.
        @param flags Resolution behavior flags.

        @return An awaitable that completes with
            `results<std::vector<ip_address>>`.
    */
    [[nodiscard]] auto resolve(std::string_view host, resolve_flags flags)
    {
        return resolve_host_awaitable(*this, host, flags);
    }

    /** Initiate an asynchronous resolve operation with flags.

        Resolves the host and service names into a list of endpoints.

        This resolver must outlive the returned awaitable.

        @param host A string identifying a location.

        @param service A string identifying the requested service.

        @param flags Flags controlling resolution behavior.

        @return An awaitable that completes with
            `results<std::vector<endpoint>>`.
    */
    [[nodiscard]] auto resolve(
        std::string_view host, std::string_view service, resolve_flags flags)
    {
        return resolve_awaitable(*this, host, service, flags);
    }

    /** Initiate an asynchronous reverse resolve operation.

        Resolves an endpoint into a hostname and service name using
        reverse DNS lookup (PTR record query).

        This resolver must outlive the returned awaitable.

        @param ep The endpoint to resolve.

        @return An awaitable that completes with
            `results<endpoint_name>`.

        @par Example
        @par !example reverse_resolve
    */
    [[nodiscard]] auto resolve(endpoint const& ep)
    {
        return reverse_resolve_awaitable(*this, ep, reverse_flags::none);
    }

    /** Initiate an asynchronous reverse resolve operation with flags.

        Resolves an endpoint into a hostname and service name using
        reverse DNS lookup (PTR record query).

        This resolver must outlive the returned awaitable.

        @param ep The endpoint to resolve.

        @param flags Flags controlling resolution behavior. See reverse_flags.

        @return An awaitable that completes with
            `results<endpoint_name>`.
    */
    [[nodiscard]] auto resolve(endpoint const& ep, reverse_flags flags)
    {
        return reverse_resolve_awaitable(*this, ep, flags);
    }

    /** Cancel any pending asynchronous operations.

        A resolve transfers no bytes, so a cancellation always wins. An
        operation reports `errc::operation_canceled` even when the lookup
        had already completed when the cancellation landed. Check
        `ec == cond::canceled` for a portable comparison.
    */
    void cancel() noexcept;

public:
    /** Define backend hooks for DNS resolution operations.

        Platform backends derive from this to implement forward and
        reverse DNS resolution via `getaddrinfo`/`getnameinfo`.
    */
    struct implementation : io_object::implementation
    {
        /** Initiate an asynchronous forward DNS resolution.

            @param cont Continuation to resume on completion; it lives in
                the awaiting frame until then.
            @param ex Executor for dispatching the completion.
            @param host The host name or address literal to resolve.
            @param service The service name or port number.
            @param flags Flags controlling the lookup.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param record Set, before the lookup can complete, to the
                lookup's record when one was started; the resumed
                caller hands it to `take_results` or `drop_results`.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> resolve(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::string_view host,
            std::string_view service,
            resolve_flags flags,
            std::stop_token token,
            std::error_code* ec,
            void** record) = 0;

        /** Return the endpoints a successful resolve found.

            Called once, from the resumed coroutine. The lookup keeps
            its native results until then, so nothing is allocated
            where a failure could not reach the caller. The record is
            released even if this throws.

            @param record The record `resolve` set.

            @throws std::bad_alloc If memory is exhausted.
        */
        virtual std::vector<endpoint> take_results(void* record) = 0;

        /** Release the record of a resolve that failed.

            @param record The record `resolve` set.
        */
        virtual void drop_results(void* record) noexcept = 0;

        /** Initiate an asynchronous reverse DNS resolution.

            @param cont Coroutine chain to resume on completion.
            @param ex Executor for dispatching the completion.
            @param ep The endpoint to resolve.
            @param flags Flags controlling the lookup.
            @param token Stop token for cancellation.
            @param ec Output error code.
            @param record Set, before the lookup can complete, to the
                lookup's record when one was started; the resumed
                caller hands it to `take_name` or `drop_name`.

            @return Coroutine handle to resume immediately.
        */
        virtual std::coroutine_handle<> reverse_resolve(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            endpoint const& ep,
            reverse_flags flags,
            std::stop_token token,
            std::error_code* ec,
            void** record) = 0;

        /** Return the name a successful reverse resolve found.

            Called once, from the resumed coroutine. The record is
            released even if this throws.

            @param record The record `reverse_resolve` set.

            @throws std::bad_alloc If memory is exhausted.
        */
        virtual endpoint_name take_name(void* record) = 0;

        /** Release the record of a reverse resolve that failed.

            @param record The record `reverse_resolve` set.
        */
        virtual void drop_name(void* record) noexcept = 0;

        /// Cancel pending resolve operations.
        virtual void cancel() noexcept = 0;
    };

protected:
    /** Adopt an existing handle.

        @param h The handle the resolver takes ownership of.
    */
    explicit resolver(handle h) noexcept : io_object(std::move(h)) {}

    /* Hand a finished resolve's record back, keeping its results only
       when it succeeded. */
    template<class Impl>
    static void finish(
        Impl& impl,
        void*& record,
        std::error_code ec,
        std::vector<endpoint>& out)
    {
        auto* r = std::exchange(record, nullptr);
        if (!r)
            return;
        if (ec)
            impl.drop_results(r);
        else
            out = impl.take_results(r);
    }

    template<class Impl>
    static void
    finish(Impl& impl, void*& record, std::error_code ec, endpoint_name& out)
    {
        auto* r = std::exchange(record, nullptr);
        if (!r)
            return;
        if (ec)
            impl.drop_name(r);
        else
            out = impl.take_name(r);
    }

private:
    inline implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }

    void take_results(
        void*& record, std::error_code ec, std::vector<endpoint>& out) const
    {
        finish(get(), record, ec, out);
    }

    void take_name(void*& record, std::error_code ec, endpoint_name& out) const
    {
        finish(get(), record, ec, out);
    }
};

} // namespace boost::corosio

#endif
