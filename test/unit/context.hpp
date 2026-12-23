//
// Copyright (c) 2026 Michael Vandeberg
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TEST_CONTEXT_HPP
#define BOOST_COROSIO_TEST_CONTEXT_HPP

/* Backend test registration macro.

   Include this header in test files that are templated on a backend
   tag value. The COROSIO_BACKEND_TESTS macro generates a struct +
   TEST_SUITE registration for every backend available on the current
   platform.

   Test names use dot-separated backend suffixes so that the test runner's
   prefix matching works correctly:
     boost.corosio.timer          -> runs all backends
     boost.corosio.timer.kqueue   -> runs only kqueue
     boost.corosio.timer.select   -> runs only select
*/

#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/backend.hpp>

// Per-backend registration macros (empty when backend not available)

#if BOOST_COROSIO_HAS_IOCP
#define COROSIO_TEST_IOCP_(impl, name) \
    struct impl##_iocp : impl<iocp>    \
    {};                                \
    TEST_SUITE(impl##_iocp, name ".iocp");
#else
#define COROSIO_TEST_IOCP_(impl, name)
#endif

#if BOOST_COROSIO_HAS_EPOLL
#define COROSIO_TEST_EPOLL_(impl, name) \
    struct impl##_epoll : impl<epoll>   \
    {};                                 \
    TEST_SUITE(impl##_epoll, name ".epoll");
#else
#define COROSIO_TEST_EPOLL_(impl, name)
#endif

#if BOOST_COROSIO_HAS_KQUEUE
#define COROSIO_TEST_KQUEUE_(impl, name) \
    struct impl##_kqueue : impl<kqueue>  \
    {};                                  \
    TEST_SUITE(impl##_kqueue, name ".kqueue");
#else
#define COROSIO_TEST_KQUEUE_(impl, name)
#endif

#if BOOST_COROSIO_HAS_SELECT
#define COROSIO_TEST_SELECT_(impl, name) \
    struct impl##_select : impl<select>  \
    {};                                  \
    TEST_SUITE(impl##_select, name ".select");
#else
#define COROSIO_TEST_SELECT_(impl, name)
#endif

#if BOOST_COROSIO_HAS_URING
#define COROSIO_TEST_URING_(impl, name) \
    struct impl##_uring : impl<uring>   \
    {};                                 \
    TEST_SUITE(impl##_uring, name ".uring");
#else
#define COROSIO_TEST_URING_(impl, name)
#endif

#define COROSIO_BACKEND_TESTS(impl, name) \
    COROSIO_TEST_IOCP_(impl, name)        \
    COROSIO_TEST_EPOLL_(impl, name)       \
    COROSIO_TEST_KQUEUE_(impl, name)      \
    COROSIO_TEST_SELECT_(impl, name)      \
    COROSIO_TEST_URING_(impl, name)

// Reactor-only test registration. Use this in test files that exercise
// reactor-backend code paths (e.g. EPOLLOUT-rearm under small SO_SNDBUF
// pressure) where the io_uring proactor's behavior is not equivalent
// and the test's timing assumptions break — see test/unit/reactor_paths.cpp
// for the motivating case.
#define COROSIO_REACTOR_BACKEND_TESTS(impl, name) \
    COROSIO_TEST_EPOLL_(impl, name)               \
    COROSIO_TEST_KQUEUE_(impl, name)              \
    COROSIO_TEST_SELECT_(impl, name)

// All backends except IOCP.
#define COROSIO_NON_IOCP_BACKEND_TESTS(impl, name) \
    COROSIO_TEST_EPOLL_(impl, name)                \
    COROSIO_TEST_KQUEUE_(impl, name)               \
    COROSIO_TEST_SELECT_(impl, name)               \
    COROSIO_TEST_URING_(impl, name)

// Defined when building with AddressSanitizer. Teardown tests run under
// it: drained operations destroy their coroutine frames, so LeakSanitizer
// checks that teardown leaks nothing.
#if defined(__SANITIZE_ADDRESS__)
#define COROSIO_TEST_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define COROSIO_TEST_HAS_ASAN 1
#endif
#endif
#ifndef COROSIO_TEST_HAS_ASAN
#define COROSIO_TEST_HAS_ASAN 0
#endif

namespace boost::corosio::test {

/** Return options that keep IOCP results on the completion port.

    In skip-on-success mode an operation that succeeds when issued
    completes inline, so a test that needs its packet still queued,
    or a fault on that packet, runs with the mode off. Other backends
    ignore the option.
*/
inline io_context_options
through_port() noexcept
{
    io_context_options opts;
    opts.skip_on_success = skip_on_success_mode::disabled;
    return opts;
}

} // namespace boost::corosio::test

#endif
