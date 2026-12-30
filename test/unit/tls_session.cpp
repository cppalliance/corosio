//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/tls_session.hpp>

#include <type_traits>
#include <utility>

#include "test_suite.hpp"

namespace boost::corosio {

// A handle converts to bool only where a condition is expected.
static_assert(!std::is_convertible_v<tls_session, bool>);
static_assert(std::is_nothrow_default_constructible_v<tls_session>);
static_assert(std::is_nothrow_move_constructible_v<tls_session>);
static_assert(std::is_nothrow_move_assignable_v<tls_session>);
static_assert(std::is_copy_constructible_v<tls_session>);

// The stream tests cover handles that hold a session.
struct tls_session_test
{
    void testEmptyHandle()
    {
        tls_session a;
        BOOST_TEST(!a);
        tls_session b = a;
        BOOST_TEST(!b);
        b = std::move(a);
        BOOST_TEST(!b);
    }

    void run()
    {
        testEmptyHandle();
    }
};

TEST_SUITE(tls_session_test, "boost.corosio.tls_session");

} // namespace boost::corosio
