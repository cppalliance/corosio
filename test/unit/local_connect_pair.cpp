//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/error.hpp>

#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/local_stream_socket.hpp>

#if BOOST_COROSIO_POSIX
#include <boost/corosio/local_datagram_socket.hpp>

#include <fcntl.h>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <filesystem>
#include <string>
#endif

#include <boost/capy/buffers.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/task.hpp>

#include <cstring>
#include <system_error>

#include "context.hpp"
#include "test_suite.hpp"

namespace boost::corosio {

template<auto Backend>
struct local_connect_pair_test
{
    void testStreamPairExchangesData()
    {
        io_context ioc(Backend);
        local_stream_socket a(ioc), b(ioc);

        BOOST_TEST(!connect_pair(a, b));
        BOOST_TEST(a.is_open());
        BOOST_TEST(b.is_open());

        auto ex = ioc.get_executor();

        char const msg[] = "ping";
        char buf[16]     = {};

        std::error_code wec, rec;
        std::size_t wn = 0, rn = 0;

        capy::run_async(ex)(
            [](local_stream_socket& s, char const* d, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out) -> capy::task<> {
                auto [ec, n] =
                    co_await s.write_some(capy::const_buffer(d, len));
                ec_out = ec;
                n_out  = n;
            }(a, msg, std::strlen(msg), wec, wn));

        capy::run_async(ex)(
            [](local_stream_socket& s, char* d, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out) -> capy::task<> {
                auto [ec, n] =
                    co_await s.read_some(capy::mutable_buffer(d, len));
                ec_out = ec;
                n_out  = n;
            }(b, buf, sizeof(buf), rec, rn));

        ioc.run();

        BOOST_TEST(!wec);
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(wn, std::strlen(msg));
        BOOST_TEST_EQ(rn, std::strlen(msg));
        BOOST_TEST_EQ(std::strncmp(buf, msg, std::strlen(msg)), 0);
    }

    void testStreamPairRejectsOpenSocket()
    {
        io_context ioc(Backend);
        local_stream_socket a(ioc), b(ioc);
        BOOST_TEST(!a.open());
        // a is open; connect_pair must refuse and leave both sockets
        // in their original state (a open, b closed).
        auto ec = connect_pair(a, b);
        BOOST_TEST(ec == error::already_open);
        BOOST_TEST(a.is_open());
        BOOST_TEST(!b.is_open());
    }

#if BOOST_COROSIO_POSIX
    // A pair leaked into an exec'd child would keep the connection open.
    void testPairIsCloseOnExec()
    {
        io_context ioc(Backend);
        local_stream_socket a(ioc), b(ioc);
        BOOST_TEST(!connect_pair(a, b));
        BOOST_TEST(::fcntl(a.native_handle(), F_GETFD) & FD_CLOEXEC);
        BOOST_TEST(::fcntl(b.native_handle(), F_GETFD) & FD_CLOEXEC);

        local_datagram_socket c(ioc), d(ioc);
        BOOST_TEST(!connect_pair(c, d));
        BOOST_TEST(::fcntl(c.native_handle(), F_GETFD) & FD_CLOEXEC);
        BOOST_TEST(::fcntl(d.native_handle(), F_GETFD) & FD_CLOEXEC);
    }

    void testDatagramPairRejectsOpenSocket()
    {
        io_context ioc(Backend);
        local_datagram_socket a(ioc), b(ioc);
        BOOST_TEST(!b.open());
        auto ec = connect_pair(a, b);
        BOOST_TEST(ec == error::already_open);
        BOOST_TEST(!a.is_open());
        BOOST_TEST(b.is_open());
    }

    void testDatagramPairExchangesData()
    {
        io_context ioc(Backend);
        local_datagram_socket a(ioc), b(ioc);

        BOOST_TEST(!connect_pair(a, b));
        BOOST_TEST(a.is_open());
        BOOST_TEST(b.is_open());

        auto ex = ioc.get_executor();

        char const msg[] = "dgram";
        char buf[16]     = {};

        std::error_code sec, rec;
        std::size_t sn = 0, rn = 0;

        capy::run_async(ex)(
            [](local_datagram_socket& s, char const* d, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out) -> capy::task<> {
                auto [ec, n] = co_await s.send(capy::const_buffer(d, len));
                ec_out       = ec;
                n_out        = n;
            }(a, msg, std::strlen(msg), sec, sn));

        capy::run_async(ex)(
            [](local_datagram_socket& s, char* d, std::size_t len,
               std::error_code& ec_out, std::size_t& n_out) -> capy::task<> {
                auto [ec, n] = co_await s.recv(capy::mutable_buffer(d, len));
                ec_out       = ec;
                n_out        = n;
            }(b, buf, sizeof(buf), rec, rn));

        ioc.run();

        BOOST_TEST(!sec);
        BOOST_TEST(!rec);
        BOOST_TEST_EQ(sn, std::strlen(msg));
        BOOST_TEST_EQ(rn, std::strlen(msg));
        BOOST_TEST_EQ(std::strncmp(buf, msg, std::strlen(msg)), 0);
    }
#endif

#if BOOST_COROSIO_HAS_IOCP
    void testLongTempPathReturnsFilenameTooLong()
    {
        namespace fs = std::filesystem;

        auto get_env = [](wchar_t const* name) -> std::pair<bool, std::wstring> {
            DWORD n = ::GetEnvironmentVariableW(name, nullptr, 0);
            if (n == 0)
                return {false, {}};
            std::wstring val(n - 1, L'\0');
            ::GetEnvironmentVariableW(name, val.data(), n);
            return {true, std::move(val)};
        };

        auto const orig_tmp  = get_env(L"TMP");
        auto const orig_temp = get_env(L"TEMP");

        std::error_code fs_ec;
        fs::path const base = fs::temp_directory_path(fs_ec);
        BOOST_TEST(!fs_ec);

        // Create a subdirectory long enough that base / long_dir /
        // "co_pair_<digits>/s" exceeds sizeof(sockaddr_un::sun_path) (108).
        fs::path const long_dir = base / std::string(95, 'x');
        fs::create_directories(long_dir, fs_ec);
        BOOST_TEST(!fs_ec);

        struct env_guard
        {
            std::pair<bool, std::wstring> tmp;
            std::pair<bool, std::wstring> temp;
            fs::path dir;
            ~env_guard()
            {
                ::SetEnvironmentVariableW(
                    L"TMP", tmp.first ? tmp.second.c_str() : nullptr);
                ::SetEnvironmentVariableW(
                    L"TEMP", temp.first ? temp.second.c_str() : nullptr);
                std::error_code ec;
                fs::remove_all(dir, ec);
            }
        } guard{orig_tmp, orig_temp, long_dir};

        auto const wdir = long_dir.wstring();
        BOOST_TEST(::SetEnvironmentVariableW(L"TMP", wdir.c_str()) != 0);
        BOOST_TEST(::SetEnvironmentVariableW(L"TEMP", wdir.c_str()) != 0);

        io_context ioc(Backend);
        local_stream_socket a(ioc), b(ioc);
        auto ec = connect_pair(a, b);
        BOOST_TEST(ec == std::errc::filename_too_long);
        BOOST_TEST(!a.is_open());
        BOOST_TEST(!b.is_open());
    }
#endif

    void run()
    {
        testStreamPairExchangesData();
        testStreamPairRejectsOpenSocket();
#if BOOST_COROSIO_HAS_IOCP
        testLongTempPathReturnsFilenameTooLong();
#endif
#if BOOST_COROSIO_POSIX
        testPairIsCloseOnExec();
        testDatagramPairRejectsOpenSocket();
        testDatagramPairExchangesData();
#endif
    }
};

COROSIO_BACKEND_TESTS(
    local_connect_pair_test, "boost.corosio.local_connect_pair")

} // namespace boost::corosio
