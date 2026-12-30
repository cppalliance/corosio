//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/tls_stream.hpp>

#include "test_suite.hpp"

namespace boost::corosio {

namespace {

// Overrides only what it must, like a backend that cannot resume.
struct minimal_tls_stream final : tls_stream
{
    capy::any_stream next;

    capy::task<capy::results<>> handshake(tls_role) override
    {
        co_return {std::error_code()};
    }
    capy::task<capy::results<>> shutdown() override
    {
        co_return {std::error_code()};
    }
    void cancel() noexcept override {}
    void reset() override {}
    void set_hostname(std::string_view) override {}
    capy::any_stream& next_layer() noexcept override
    {
        return next;
    }
    capy::any_stream const& next_layer() const noexcept override
    {
        return next;
    }
    std::string_view name() const noexcept override
    {
        return "minimal";
    }
    capy::task<capy::results<std::size_t>>
    do_read_some(capy::mutable_buffer) override
    {
        co_return {std::error_code(), 0};
    }
    capy::task<capy::results<std::size_t>>
    do_write_some(capy::const_buffer) override
    {
        co_return {std::error_code(), 0};
    }
};

} // namespace

struct tls_stream_test
{
    // A stream without support for sessions has none and resumes none.
    void testSessionDefaults()
    {
        minimal_tls_stream derived;
        tls_stream& stream = derived;
        BOOST_TEST(!stream.session());
        BOOST_TEST(!stream.session_reused());
        stream.set_session(stream.session());
        BOOST_TEST(!stream.session());
        BOOST_TEST(!stream.session_reused());
    }

    void run()
    {
        testSessionDefaults();
    }
};

TEST_SUITE(tls_stream_test, "boost.corosio.tls_stream");

} // namespace boost::corosio
