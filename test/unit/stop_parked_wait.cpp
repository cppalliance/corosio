//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// A stop on a parked wait completes it alone, on every kind of object.
// The canceller finds the wait among the object's parked operations, so
// each object type is exercised separately.

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/posix_stream_descriptor.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/wait_type.hpp>

#include <boost/capy/cond.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <chrono>
#include <stop_token>
#include <system_error>

#include <unistd.h>

#include "context.hpp"
#include "must.hpp"
#include "temp_path.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct stop_parked_wait_test
{
    static constexpr auto safety = std::chrono::seconds(5);

    // Park a read wait on `obj`, stop it, and check it alone completes.
    template<class Object>
    static void stop_read_wait(io_context& ioc, Object& obj)
    {
        auto ex = ioc.get_executor();
        std::stop_source stop;
        std::error_code ec;
        int resumed = 0;
        capy::run_async(ex, stop.get_token())(
            [](Object& o, std::error_code& out, int& done) -> capy::task<> {
                auto [e] = co_await o.wait(wait_type::read);
                out      = e;
                ++done;
            }(obj, ec, resumed));
        capy::run_async(ex)([](std::stop_source& s) -> capy::task<> {
            s.request_stop();
            co_return;
        }(stop));
        ioc.run_for(safety);

        BOOST_TEST_EQ(resumed, 1);
        BOOST_TEST(ec == capy::cond::canceled);
    }

    void testTcpAcceptor()
    {
        io_context ioc(Backend);
        tcp_acceptor acc(ioc);
        BOOST_TEST(!acc.open());
        BOOST_TEST(!acc.set_option(socket_option::reuse_address(true)));
        BOOST_TEST(!acc.bind(endpoint(ipv4_address::loopback(), 0)));
        BOOST_TEST(!acc.listen());
        stop_read_wait(ioc, acc);
    }

    void testLocalStreamAcceptor()
    {
        io_context ioc(Backend);
        test::temp_socket_dir dir;
        local_stream_acceptor acc(
            ioc, test::must(make_local_endpoint(dir.path())));
        stop_read_wait(ioc, acc);
    }

    void testLocalStreamSocket()
    {
        io_context ioc(Backend);
        local_stream_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));
        stop_read_wait(ioc, a);
    }

    void testDescriptor()
    {
        io_context ioc(Backend);
        int fds[2];
        BOOST_TEST_EQ(::pipe(fds), 0);
        posix_stream_descriptor d(ioc);
        BOOST_TEST(!d.assign(fds[0]));
        stop_read_wait(ioc, d);
        ::close(fds[1]);
    }

    void run()
    {
        testTcpAcceptor();
        testLocalStreamAcceptor();
        testLocalStreamSocket();
        testDescriptor();
    }
};

COROSIO_BACKEND_TESTS(stop_parked_wait_test, "boost.corosio.stop_parked_wait")

} // namespace boost::corosio

#endif
