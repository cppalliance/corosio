//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/native/native_resolver.hpp>
#include <boost/corosio/native/native_io_context.hpp>

#include <boost/corosio/detail/platform.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <cstddef>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#if BOOST_COROSIO_POSIX
#include <boost/capy/ex/coro_chain.hpp>
#include <cerrno>
#include <coroutine>
#include <netdb.h>
#endif

#include "context.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct native_resolver_test
{
    // resolve(host, service) - forward resolution
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_resolver<Backend>&>().resolve(
                std::declval<std::string_view>(),
                std::declval<std::string_view>())),
            decltype(std::declval<resolver&>().resolve(
                std::declval<std::string_view>(),
                std::declval<std::string_view>()))>,
        "native_resolver::resolve(host, service) must shadow "
        "resolver::resolve");
    // resolve(host) - host-only resolution
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_resolver<Backend>&>().resolve(
                std::declval<std::string_view>())),
            decltype(std::declval<resolver&>().resolve(
                std::declval<std::string_view>()))>,
        "native_resolver::resolve(host) must shadow resolver::resolve");
    // resolve(host, flags) - host-only resolution with flags
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_resolver<Backend>&>().resolve(
                std::declval<std::string_view>(),
                std::declval<resolve_flags>())),
            decltype(std::declval<resolver&>().resolve(
                std::declval<std::string_view>(),
                std::declval<resolve_flags>()))>,
        "native_resolver::resolve(host, flags) must shadow resolver::resolve");
    // resolve(endpoint) - reverse resolution
    static_assert(
        !std::is_same_v<
            decltype(std::declval<native_resolver<Backend>&>().resolve(
                std::declval<endpoint const&>())),
            decltype(std::declval<resolver&>().resolve(
                std::declval<endpoint const&>()))>,
        "native_resolver::resolve(endpoint) must shadow resolver::resolve");

    void testResolverConstruct()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);
        BOOST_TEST_PASS();
    }

    void testResolverResolve()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);

        bool done = false;
        std::error_code result_ec;

        auto task = [](native_resolver<Backend>& r_ref, std::error_code& ec_out,
                       bool& done_out) -> capy::task<> {
            auto [ec, results] = co_await r_ref.resolve("localhost", "80");
            ec_out             = ec;
            done_out           = true;
        };
        capy::run_async(ctx.get_executor())(task(r, result_ec, done));

        ctx.run();
        BOOST_TEST(done);
        BOOST_TEST(!result_ec);
    }

    void testResolverResolveHostOnly()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);

        bool done = false;
        std::error_code result_ec;
        std::vector<ip_address> addrs;

        auto task = [](native_resolver<Backend>& r_ref, std::error_code& ec_out,
                       std::vector<ip_address>& out,
                       bool& done_out) -> capy::task<> {
            auto [ec, res] = co_await r_ref.resolve("localhost");
            static_assert(
                std::is_same_v<decltype(res), std::vector<ip_address>>);
            ec_out   = ec;
            out      = std::move(res);
            done_out = true;
        };
        capy::run_async(ctx.get_executor())(task(r, result_ec, addrs, done));

        ctx.run();
        BOOST_TEST(done);
        BOOST_TEST(!result_ec);
        BOOST_TEST(!addrs.empty());
        for (auto const& a : addrs)
            BOOST_TEST(a.is_loopback());
        for (std::size_t i = 0; i < addrs.size(); ++i)
            for (std::size_t j = i + 1; j < addrs.size(); ++j)
                BOOST_TEST(addrs[i] != addrs[j]);
    }

    void testResolverResolveHostOnlyFlags()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);

        bool done = false;
        std::error_code num_ec;
        std::vector<ip_address> num_addrs;
        std::error_code bad_ec;
        std::vector<ip_address> bad_addrs;

        auto task = [](native_resolver<Backend>& r_ref,
                       std::error_code& num_ec_out,
                       std::vector<ip_address>& num_out,
                       std::error_code& bad_ec_out,
                       std::vector<ip_address>& bad_out,
                       bool& done_out) -> capy::task<> {
            auto [ec1, res1] = co_await r_ref.resolve(
                "127.0.0.1", resolve_flags::numeric_host);
            static_assert(
                std::is_same_v<decltype(res1), std::vector<ip_address>>);
            num_ec_out = ec1;
            num_out    = std::move(res1);

            auto [ec2, res2] = co_await r_ref.resolve(
                "localhost", resolve_flags::numeric_host);
            bad_ec_out = ec2;
            bad_out    = std::move(res2);
            done_out   = true;
        };
        capy::run_async(ctx.get_executor())(
            task(r, num_ec, num_addrs, bad_ec, bad_addrs, done));

        ctx.run();
        BOOST_TEST(done);
        BOOST_TEST(!num_ec);
        BOOST_TEST_EQ(num_addrs.size(), 1u);
        BOOST_TEST(num_addrs.at(0) == ip_address(ipv4_address::loopback()));
        BOOST_TEST(bad_ec);
        BOOST_TEST(bad_addrs.empty());
    }

    void testResolverResolveHostOnlyStopToken()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);

        std::stop_source ss;
        ss.request_stop();
        bool done = false;
        std::error_code result_ec;
        std::vector<ip_address> addrs;

        auto task = [](native_resolver<Backend>& r_ref, std::error_code& ec_out,
                       std::vector<ip_address>& out,
                       bool& done_out) -> capy::task<> {
            auto [ec, res] = co_await r_ref.resolve("localhost");
            ec_out         = ec;
            out            = std::move(res);
            done_out       = true;
        };
        capy::run_async(ctx.get_executor(), ss.get_token())(
            task(r, result_ec, addrs, done));
        ctx.run();

        BOOST_TEST(done);
        BOOST_TEST(result_ec == capy::cond::canceled);
        BOOST_TEST(addrs.empty());
    }

    void testResolverStopToken()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> r(ctx);

        std::stop_source ss;
        bool done = false;
        std::error_code result_ec;

        auto task = [](native_resolver<Backend>& r_ref, std::error_code& ec_out,
                       bool& done_out) -> capy::task<> {
            auto [ec, res] = co_await r_ref.resolve("localhost", "80");
            ec_out         = ec;
            done_out       = true;
        };
        // run_async drives the task to its first suspension before
        // returning, so requesting stop now lands while the resolve is
        // in flight and the cancel surfaces at await_resume.
        capy::run_async(
            ctx.get_executor(), ss.get_token())(task(r, result_ec, done));
        ss.request_stop();
        ctx.run();

        BOOST_TEST(done);
        BOOST_TEST(result_ec == capy::cond::canceled);
    }

    void testResolverPolymorphicSlice()
    {
        native_io_context<Backend> ctx;
        native_resolver<Backend> nr(ctx);

        [[maybe_unused]] resolver& base = nr;
        BOOST_TEST_PASS();
    }

    void run()
    {
        testResolverConstruct();
        testResolverResolve();
        testResolverResolveHostOnly();
        testResolverResolveHostOnlyFlags();
        testResolverResolveHostOnlyStopToken();
        testResolverStopToken();
        testResolverPolymorphicSlice();
    }
};

#if BOOST_COROSIO_POSIX
// Direct coverage of make_gai_error switch arms. Real getaddrinfo()
// implementations rarely return anything but EAI_NONAME for synthetic
// inputs, so we drive the helper directly.
struct posix_resolver_gai_error_test
{
    static void check_mapped(int gai_err, std::errc expected)
    {
        auto ec = detail::posix_resolver_detail::make_gai_error(gai_err);
        BOOST_TEST(ec == expected);
    }

    void testEachArm()
    {
        check_mapped(EAI_AGAIN, std::errc::resource_unavailable_try_again);
        check_mapped(EAI_BADFLAGS, std::errc::invalid_argument);
        check_mapped(EAI_FAIL, std::errc::io_error);
        check_mapped(EAI_FAMILY, std::errc::address_family_not_supported);
        check_mapped(EAI_MEMORY, std::errc::not_enough_memory);
        check_mapped(EAI_SERVICE, std::errc::invalid_argument);
        check_mapped(EAI_SOCKTYPE, std::errc::not_supported);

        // EAI_SYSTEM uses the saved errno passed from the worker thread,
        // ignoring the calling thread's errno.
        errno       = EAGAIN;
        auto sys_ec = detail::posix_resolver_detail::make_gai_error(
            EAI_SYSTEM, EINVAL);
        BOOST_TEST(sys_ec == std::errc::invalid_argument);

        // EAI_SYSTEM with saved errno == 0 falls back to io_error rather
        // than returning a falsy success error_code or reading errno.
        errno          = EAGAIN;
        auto zero_ec   = detail::posix_resolver_detail::make_gai_error(
            EAI_SYSTEM, 0);
        BOOST_TEST(zero_ec == std::errc::io_error);

        // Default arm: unknown gai value falls through to io_error.
        check_mapped(9999, std::errc::io_error);
    }

    struct noop_executor
    {
        io_context* ctx_;

        bool operator==(noop_executor const& o) const noexcept
        {
            return ctx_ == o.ctx_;
        }

        io_context& context() const noexcept
        {
            return *ctx_;
        }

        void on_work_started() const noexcept {}
        void on_work_finished() const noexcept {}

        std::coroutine_handle<> dispatch(capy::coro_chain&&) const noexcept
        {
            return std::noop_coroutine();
        }

        void post(capy::work_item&&) const noexcept {}
    };

    void testEaiSystemDoesNotReadSchedulerErrno()
    {
        // Reproduces #451: when resolve_op or reverse_resolve_op completes
        // with EAI_SYSTEM on the scheduler thread while scheduler errno is 0,
        // reading thread-local errno produces a falsy (success) error_code.
        io_context ctx;
        auto& svc = ctx.use_service<detail::posix_resolver_service>();
        noop_executor ex{&ctx};

        // Forward resolve_op: uses worker-captured sys_errno, ignoring
        // scheduler thread's errno (both non-zero unrelated errno and 0).
        {
            auto* raw = static_cast<detail::posix_resolver*>(svc.construct());
            std::error_code ec;
            raw->resolves_.first().reset();
            raw->resolves_.first().ec_out      = &ec;
            raw->resolves_.first().svc         = &svc;
            raw->resolves_.first().ex          = ex;
            raw->resolves_.first().cont        = capy::coro_chain{};
            raw->resolves_.first().gai_error   = EAI_SYSTEM;
            raw->resolves_.first().sys_errno   = ENOMEM;
            raw->resolves_.first().object_ref_ = detail::object_ref(raw);
            svc.work_started();

            errno = EAGAIN;
            raw->resolves_.first()();
            svc.destroy(raw);
            BOOST_TEST(ec == std::errc::not_enough_memory);
        }
        {
            auto* raw = static_cast<detail::posix_resolver*>(svc.construct());
            std::error_code ec;
            raw->resolves_.first().reset();
            raw->resolves_.first().ec_out      = &ec;
            raw->resolves_.first().svc         = &svc;
            raw->resolves_.first().ex          = ex;
            raw->resolves_.first().cont        = capy::coro_chain{};
            raw->resolves_.first().gai_error   = EAI_SYSTEM;
            raw->resolves_.first().sys_errno   = 0;
            raw->resolves_.first().object_ref_ = detail::object_ref(raw);
            svc.work_started();

            errno = 0;
            raw->resolves_.first()();
            svc.destroy(raw);
            BOOST_TEST(ec == std::errc::io_error);
        }

        // Reverse resolve_op: uses worker-captured sys_errno, ignoring
        // scheduler thread's errno (both non-zero unrelated errno and 0).
        {
            auto* raw = static_cast<detail::posix_resolver*>(svc.construct());
            std::error_code ec;
            raw->reverses_.first().reset();
            raw->reverses_.first().ec_out      = &ec;
            raw->reverses_.first().svc         = &svc;
            raw->reverses_.first().ex          = ex;
            raw->reverses_.first().cont        = capy::coro_chain{};
            raw->reverses_.first().gai_error   = EAI_SYSTEM;
            raw->reverses_.first().sys_errno   = ENOMEM;
            raw->reverses_.first().object_ref_ = detail::object_ref(raw);
            svc.work_started();

            errno = EAGAIN;
            raw->reverses_.first()();
            svc.destroy(raw);
            BOOST_TEST(ec == std::errc::not_enough_memory);
        }
        {
            auto* raw = static_cast<detail::posix_resolver*>(svc.construct());
            std::error_code ec;
            raw->reverses_.first().reset();
            raw->reverses_.first().ec_out      = &ec;
            raw->reverses_.first().svc         = &svc;
            raw->reverses_.first().ex          = ex;
            raw->reverses_.first().cont        = capy::coro_chain{};
            raw->reverses_.first().gai_error   = EAI_SYSTEM;
            raw->reverses_.first().sys_errno   = 0;
            raw->reverses_.first().object_ref_ = detail::object_ref(raw);
            svc.work_started();

            errno = 0;
            raw->reverses_.first()();
            svc.destroy(raw);
            BOOST_TEST(ec == std::errc::io_error);
        }
    }

    void run()
    {
        testEachArm();
        testEaiSystemDoesNotReadSchedulerErrno();
    }
};

TEST_SUITE(
    posix_resolver_gai_error_test,
    "boost.corosio.native.resolver.posix.make_gai_error");
#endif

COROSIO_BACKEND_TESTS(native_resolver_test, "boost.corosio.native.resolver")

} // namespace boost::corosio
