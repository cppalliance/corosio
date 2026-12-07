//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Demo 2: Pure-Sender HTTP/1.1 Client, Timeouts/Cancellation, and Lossless (ec, n)
//
// Part 2a: Pure stdexec HTTP/1.1 client (zero coroutine frames) defaulting to
//          http://boost.org/ with CLI URL override (--self-test skips internet).
// Part 2b: Loopback HTTP corosio::tcp_server answered by the pure-sender client,
//          plus connection_refused, corosio::timeout, and delay+stop_token cancel.
// Part 2c: Side-by-side lossless (ec, n) verification across async_read_some,
//          as_results_sender, capy::task<std::error_code>, and direct capy::task.

#include "corosio_exec.hpp"

#include <boost/corosio/tcp_server.hpp>
#include <boost/corosio/test/socket_pair.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/*
    Demo 2 overview:
    - http_client_state holds all socket, resolver, buffer, and outcome fields
      by value outside the sender expressions so async_read_some / async_write
      side-channel pointers (&st.chunk_read, &st.total_written) stay valid
      across completions, error recovery, and cancellation.
    - Side-channel byte counts (*out_) are always written in
      out_awaitable::await_resume() before the bridge evaluates ec, so
      upon_error/let_error handlers always inspect st.chunk_read first before
      handling eof or any transfer error.
    - Loopback server tests tie srv.stop() to atomic completion counters inside
      outcome_receiver callbacks before srv.join().
*/

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;
using namespace std::chrono_literals;

namespace {

// ---------------------------------------------------------------------------
// Minimal HTTP URL parser: http://host[:port][/path] or host[:port][/path]
// ---------------------------------------------------------------------------

struct parsed_url
{
    std::string host;
    std::string port = "80";
    std::string path = "/";
    std::string host_header;
};

std::optional<parsed_url>
parse_http_url(std::string_view url)
{
    if(url.empty())
        return std::nullopt;

    if(auto scheme_pos = url.find("://"); scheme_pos != std::string_view::npos)
    {
        if(url.substr(0, scheme_pos) != "http")
            return std::nullopt;
        url.remove_prefix(scheme_pos + 3);
    }

    // Strip any #fragment before separating authority and path (keeping ?query).
    if(auto hash_pos = url.find('#'); hash_pos != std::string_view::npos)
        url = url.substr(0, hash_pos);

    auto slash_pos = url.find('/');
    std::string_view authority =
        slash_pos == std::string_view::npos ? url : url.substr(0, slash_pos);
    std::string_view path =
        slash_pos == std::string_view::npos ? "/" : url.substr(slash_pos);

    if(authority.empty())
        return std::nullopt;

    parsed_url out;
    out.path = std::string(path);

    if(authority.front() == '[')
    {
        auto close_bracket = authority.find(']');
        if(close_bracket == std::string_view::npos)
            return std::nullopt;
        out.host = std::string(authority.substr(1, close_bracket - 1));
        auto rest = authority.substr(close_bracket + 1);
        if(!rest.empty())
        {
            if(rest.front() != ':' || rest.size() == 1)
                return std::nullopt;
            out.port = std::string(rest.substr(1));
        }
        out.host_header = out.port == "80"
            ? "[" + out.host + "]"
            : "[" + out.host + "]:" + out.port;
    }
    else
    {
        auto colon_pos = authority.rfind(':');
        if(colon_pos != std::string_view::npos)
        {
            out.host = std::string(authority.substr(0, colon_pos));
            out.port = std::string(authority.substr(colon_pos + 1));
            if(out.port.empty())
                return std::nullopt;
        }
        else
        {
            out.host = std::string(authority);
        }
        out.host_header = out.port == "80"
            ? out.host
            : out.host + ":" + out.port;
    }

    if(out.host.empty())
        return std::nullopt;

    return out;
}

// ---------------------------------------------------------------------------
// Sender-composed HTTP/1.1 client state and pipeline (zero user coroutines)
// ---------------------------------------------------------------------------

struct http_client_state
{
    corosio::resolver res;
    corosio::tcp_socket sock;
    parsed_url target;
    std::vector<corosio::endpoint> endpoints;
    std::size_t ep_idx = 0;
    bool connected = false;
    std::error_code connect_ec{};
    std::string request;
    std::size_t total_written = 0;
    std::array<char, 4096> buf{};
    std::size_t chunk_read = 0;
    std::string response;
    std::error_code read_ec{};
    std::exception_ptr eptr{};
    std::chrono::milliseconds connect_timeout{5000};
    std::chrono::milliseconds read_timeout{5000};

    http_client_state(
        corosio::io_context& ioc,
        parsed_url url,
        std::chrono::milliseconds cto = 5000ms,
        std::chrono::milliseconds rto = 5000ms)
        : res(ioc)
        , sock(ioc)
        , target(std::move(url))
        , connect_timeout(cto)
        , read_timeout(rto)
    {
        request = "GET " + target.path + " HTTP/1.1\r\n"
                  "Host: " + target.host_header + "\r\n"
                  "User-Agent: corosio-stdexec/1.0\r\n"
                  "Connection: close\r\n"
                  "\r\n";
    }
};

auto make_http_get_sender(http_client_state& st)
{
    return corosio_exec::async_resolve(
               st.res, st.target.host, st.target.port, &st.endpoints)
        | ex::let_value([&st]() {
            return corosio_exec::split_ec(
                ex::just()
                | ex::then([&st]() noexcept -> std::error_code {
                    if(st.endpoints.empty())
                        return std::make_error_code(std::errc::host_unreachable);
                    return {};
                }));
        })
        | ex::let_value([&st]() {
            return exec::repeat_until(
                ex::let_value(ex::just(), [&st]() {
                    return corosio_exec::async_connect_for(
                        st.sock,
                        st.endpoints[st.ep_idx],
                        st.connect_timeout);
                })
                | ex::then([&st]() noexcept {
                    st.connected = true;
                    return true;
                })
                | ex::upon_error([&st](auto&& e) noexcept {
                    st.sock.close();
                    if constexpr (std::is_same_v<
                                      std::decay_t<decltype(e)>,
                                      std::error_code>)
                    {
                        st.connect_ec = e;
                        ++st.ep_idx;
                        return st.ep_idx >= st.endpoints.size();
                    }
                    else if constexpr (std::is_same_v<
                                           std::decay_t<decltype(e)>,
                                           std::exception_ptr>)
                    {
                        st.eptr = std::move(e);
                    }
                    else
                    {
                        st.eptr = std::make_exception_ptr(e);
                    }
                    return true;
                }));
        })
        | ex::let_value([&st]() {
            return corosio_exec::split_ec(
                ex::just()
                | ex::then([&st]() -> std::error_code {
                    if(st.eptr)
                        std::rethrow_exception(st.eptr);
                    if(st.connected)
                        return {};
                    if(st.connect_ec)
                        return st.connect_ec;
                    return std::make_error_code(std::errc::connection_refused);
                }));
        })
        | ex::let_value([&st]() {
            return corosio_exec::async_write(
                st.sock,
                capy::const_buffer(st.request.data(), st.request.size()),
                &st.total_written);
        })
        | ex::let_value([&st]() {
            return exec::repeat_until(
                ex::let_value(ex::just(), [&st]() {
                    return corosio_exec::async_read_some_for(
                        st.sock,
                        capy::mutable_buffer(st.buf.data(), st.buf.size()),
                        &st.chunk_read,
                        st.read_timeout);
                })
                | ex::then([&st]() {
                    st.response.append(st.buf.data(), st.chunk_read);
                    st.chunk_read = 0;
                    return false;
                })
                | ex::upon_error([&st](auto&& e) {
                    // Always preserve partial bytes received alongside eof/reset.
                    if(st.chunk_read > 0)
                    {
                        st.response.append(st.buf.data(), st.chunk_read);
                        st.chunk_read = 0;
                    }
                    if constexpr (std::is_same_v<
                                      std::decay_t<decltype(e)>,
                                      std::error_code>)
                    {
                        if(e == capy::cond::eof)
                            return true;
                        st.read_ec = e;
                    }
                    else if constexpr (std::is_same_v<
                                           std::decay_t<decltype(e)>,
                                           std::exception_ptr>)
                    {
                        st.eptr = std::move(e);
                    }
                    else
                    {
                        st.eptr = std::make_exception_ptr(e);
                    }
                    return true;
                }));
        })
        | ex::let_value([&st]() {
            return corosio_exec::split_ec(
                ex::just()
                | ex::then([&st]() -> std::error_code {
                    if(st.eptr)
                        std::rethrow_exception(st.eptr);
                    return st.read_ec;
                }));
        });
}

// ---------------------------------------------------------------------------
// Part 2a: Live HTTP/1.1 client (defaults to http://boost.org/)
// ---------------------------------------------------------------------------

void run_live_http(parsed_url const& url)
{
    corosio::io_context ioc;
    http_client_state st(ioc, url, 8000ms, 8000ms);
    auto out = corosio_exec::run_sender(ioc, make_http_get_sender(st));

    if(out.stopped || out.has_error() || !out.succeeded)
    {
        std::cerr << "[Demo 2a] HTTP GET failed for http://" << url.host_header
                  << url.path;
        if(out.ec)
            std::cerr << ": " << out.ec.message();
        std::cerr << '\n';
        corosio_exec::check(false);
    }

    corosio_exec::check(!st.endpoints.empty());
    corosio_exec::check(st.total_written == st.request.size());
    corosio_exec::check(st.response.starts_with("HTTP/1."));

    auto line_end = st.response.find("\r\n");
    std::string_view status_line = line_end == std::string::npos
        ? std::string_view(st.response)
        : std::string_view(st.response).substr(0, line_end);

    std::cout << "[Demo 2a] Live pure-sender GET http://" << url.host_header
              << url.path << " -> " << status_line
              << " (" << st.response.size() << " bytes)\n"
              << st.response << "\n";
}

// ---------------------------------------------------------------------------
// Loopback HTTP server built with corosio::tcp_server + capy::task
// ---------------------------------------------------------------------------

class http_test_worker final : public corosio::tcp_server::worker_base
{
    corosio::io_context& ioc_;
    corosio::tcp_socket sock_;

public:
    explicit http_test_worker(corosio::io_context& ioc)
        : ioc_(ioc)
        , sock_(ioc)
    {
    }

    corosio::tcp_socket& socket() override
    {
        return sock_;
    }

    void run(corosio::tcp_server::launcher launch) override
    {
        launch(ioc_.get_executor(), handle_connection());
    }

private:
    capy::task<void> handle_connection()
    {
        std::string req;
        char buf[1024];
        for(;;)
        {
            auto [rec, rn] = co_await sock_.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            req.append(buf, rn);
            if(req.find("\r\n\r\n") != std::string::npos || rec)
                break;
        }

        if(req.starts_with("GET /hello "))
        {
            std::string_view reply =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/plain\r\n"
                "Connection: close\r\n"
                "\r\n"
                "Hello from corosio::tcp_server!\n";
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(reply.data(), reply.size()));
            std::ignore = sock_.shutdown(corosio::tcp_socket::shutdown_send);
            sock_.close();
        }
        else if(req.starts_with("GET /partial "))
        {
            std::string_view hdr =
                "HTTP/1.1 200 OK\r\n"
                "Connection: close\r\n"
                "\r\n";
            std::string_view body1 = "part1-";
            std::string_view body2 = "part2-eof";
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(hdr.data(), hdr.size()));
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(body1.data(), body1.size()));
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(body2.data(), body2.size()));
            std::ignore = sock_.shutdown(corosio::tcp_socket::shutdown_send);
            sock_.close();
        }
        else if(req.starts_with("GET /slow "))
        {
            // Hold socket open until stop_token cancels delay or test closes.
            std::ignore = co_await corosio::delay(5000ms);
            sock_.close();
        }
        else
        {
            std::string_view reply =
                "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n";
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(reply.data(), reply.size()));
            sock_.close();
        }
    }
};

bool is_connection_refused(std::error_code ec) noexcept
{
    if(ec == std::errc::connection_refused)
        return true;
#ifdef _WIN32
    // MinGW libstdc++ system_category may not map Win32
    // ERROR_CONNECTION_REFUSED (1225) or WSAECONNREFUSED (10061) to errc.
    if(ec.category() == std::system_category() &&
       (ec.value() == 1225 || ec.value() == 10061))
        return true;
#endif
    return false;
}

std::string
http_body(std::string_view resp)
{
    auto pos = resp.find("\r\n\r\n");
    if(pos == std::string_view::npos)
        return {};
    return std::string(resp.substr(pos + 4));
}

// ---------------------------------------------------------------------------
// Part 2b: Loopback HTTP, connection_refused, timeout, and delay cancellation
// ---------------------------------------------------------------------------

void test_loopback_http_and_failures()
{
    // 1. Loopback HTTP/1.1 GET /hello
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<http_test_worker>> workers;
        for(int i = 0; i < 4; ++i)
            workers.push_back(std::make_unique<http_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        auto url = parse_http_url(
            "http://127.0.0.1:" + std::to_string(ep.port()) + "/hello");
        corosio_exec::check(url.has_value());

        http_client_state st(ioc, *url);
        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::starts_on(corosio_exec::io_scheduler{ioc}, make_http_get_sender(st)),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc}, &out,
                [&]() noexcept { srv.stop(); }));
        ex::start(op);
        ioc.run();
        srv.join();

        corosio_exec::check(out.succeeded);
        corosio_exec::check(!out.has_error());
        corosio_exec::check(!out.stopped);
        corosio_exec::check(st.response.starts_with("HTTP/1.1 200 OK"));
        corosio_exec::check(
            http_body(st.response) == "Hello from corosio::tcp_server!\n");
    }

    // 2. connection_refused against an unbound loopback port
    {
        corosio::io_context ioc;
        std::uint16_t unused_port = 0;
        {
            corosio::tcp_acceptor acc(
                ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
            unused_port = acc.local_endpoint().port();
            acc.close();
        }

        auto url = parse_http_url(
            "http://127.0.0.1:" + std::to_string(unused_port) + "/hello");
        corosio_exec::check(url.has_value());

        http_client_state st(ioc, *url, 5000ms, 5000ms);
        auto out = corosio_exec::run_sender(ioc, make_http_get_sender(st));

        corosio_exec::check(!out.succeeded);
        corosio_exec::check(!out.stopped);
        corosio_exec::check(out.ec != capy::cond::timeout);
        corosio_exec::check(is_connection_refused(out.ec));
    }

    // 3. corosio::timeout expiry while reading from silent /slow handler
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<http_test_worker>> workers;
        for(int i = 0; i < 2; ++i)
            workers.push_back(std::make_unique<http_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        auto url = parse_http_url(
            "http://127.0.0.1:" + std::to_string(ep.port()) + "/slow");
        corosio_exec::check(url.has_value());

        http_client_state st(ioc, *url, 1000ms, 50ms);
        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::starts_on(corosio_exec::io_scheduler{ioc}, make_http_get_sender(st)),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc}, &out,
                [&]() noexcept {
                    st.sock.close();
                    srv.stop();
                }));
        ex::start(op);
        ioc.run();
        srv.join();

        corosio_exec::check(!out.succeeded);
        corosio_exec::check(!out.stopped);
        corosio_exec::check(out.ec == capy::cond::timeout);
    }

    // 4. corosio::delay + inplace_stop_source::request_stop() cancellation race
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<http_test_worker>> workers;
        for(int i = 0; i < 2; ++i)
            workers.push_back(std::make_unique<http_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        auto url = parse_http_url(
            "http://127.0.0.1:" + std::to_string(ep.port()) + "/slow");
        corosio_exec::check(url.has_value());

        http_client_state st(ioc, *url, 1000ms, 5000ms);
        ex::inplace_stop_source stop_src;
        std::atomic<int> remaining{2};

        auto finish_branch = [&]() noexcept {
            if(remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                st.sock.close();
                srv.stop();
            }
        };

        corosio_exec::sender_outcome client_out;
        corosio_exec::sender_outcome timer_out;

        auto op_client = ex::connect(
            ex::starts_on(
                corosio_exec::io_scheduler{ioc},
                make_http_get_sender(st)),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc},
                stop_src.get_token(),
                &client_out,
                finish_branch));

        auto op_timer = ex::connect(
            ex::starts_on(
                corosio_exec::io_scheduler{ioc},
                corosio_exec::async_delay(30ms)
                | ex::then([&]() noexcept { stop_src.request_stop(); })),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc},
                &timer_out,
                finish_branch));

        ex::start(op_client);
        ex::start(op_timer);
        ioc.run();
        srv.join();

        corosio_exec::check(timer_out.succeeded);
        corosio_exec::check(client_out.stopped);
        corosio_exec::check(!client_out.succeeded);
        corosio_exec::check(!client_out.has_error());
    }

    std::cout << "[Demo 2b] Loopback HTTP + refused + timeout + delay/stop verified\n";
}

// ---------------------------------------------------------------------------
// Part 2c: Side-by-side lossless (ec, n) verification across 4 patterns
// ---------------------------------------------------------------------------

void test_lossless_ec_n_patterns()
{
    corosio::io_context ioc;
    corosio::tcp_server srv(ioc, ioc.get_executor());
    corosio_exec::check(!srv.bind(
        corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
    std::vector<std::unique_ptr<http_test_worker>> workers;
    for(int i = 0; i < 4; ++i)
        workers.push_back(std::make_unique<http_test_worker>(ioc));
    srv.set_workers(std::move(workers));
    srv.start();

    auto ep = srv.local_endpoint();
    auto url = parse_http_url(
        "http://127.0.0.1:" + std::to_string(ep.port()) + "/partial");
    corosio_exec::check(url.has_value());

    std::atomic<int> remaining{4};
    auto on_done = [&]() noexcept {
        if(remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            srv.stop();
    };

    // Pattern 1: Zero-coroutine side-channel async_read_some(..., &n)
    std::string out_1;
    std::string req_1 = "GET /partial HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    corosio::tcp_socket sock_1(ioc);
    std::array<char, 7> buf_1{}; // intentionally small chunks
    std::size_t n_1 = 0;
    std::error_code ec_1{};
    corosio_exec::sender_outcome res_1;

    auto op_1 = ex::connect(
        ex::starts_on(
            corosio_exec::io_scheduler{ioc},
            corosio_exec::async_connect(sock_1, ep)
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    sock_1, capy::const_buffer(req_1.data(), req_1.size()));
            })
            | ex::let_value([&]() {
                return exec::repeat_until(
                    ex::let_value(ex::just(), [&]() {
                        return corosio_exec::async_read_some(
                            sock_1,
                            capy::mutable_buffer(buf_1.data(), buf_1.size()),
                            &n_1);
                    })
                    | ex::then([&]() {
                        out_1.append(buf_1.data(), n_1);
                        n_1 = 0;
                        return false;
                    })
                    | ex::upon_error([&](auto&& e) {
                        if(n_1 > 0)
                        {
                            out_1.append(buf_1.data(), n_1);
                            n_1 = 0;
                        }
                        if constexpr (std::is_same_v<
                                          std::decay_t<decltype(e)>,
                                          std::error_code>)
                        {
                            if(e != capy::cond::eof)
                                ec_1 = e;
                        }
                        else if constexpr (std::is_same_v<
                                               std::decay_t<decltype(e)>,
                                               std::exception_ptr>)
                        {
                            std::rethrow_exception(e);
                        }
                        return true;
                    }));
            })),
        corosio_exec::make_outcome_receiver(
            corosio_exec::io_scheduler{ioc}, &res_1, on_done));

    // Pattern 2: Zero-coroutine as_results_sender(sock.read_some(buf))
    std::string out_2;
    std::string req_2 = req_1;
    corosio::tcp_socket sock_2(ioc);
    std::array<char, 7> buf_2{};
    std::error_code ec_2{};
    corosio_exec::sender_outcome res_2;

    auto op_2 = ex::connect(
        ex::starts_on(
            corosio_exec::io_scheduler{ioc},
            corosio_exec::async_connect(sock_2, ep)
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    sock_2, capy::const_buffer(req_2.data(), req_2.size()));
            })
            | ex::let_value([&]() {
                return exec::repeat_until(
                    ex::let_value(ex::just(), [&]() {
                        return corosio_exec::as_results_sender(
                            sock_2.read_some(
                                capy::mutable_buffer(buf_2.data(), buf_2.size())));
                    })
                    | ex::then([&](capy::results<std::size_t> r) {
                        auto [ec, n] = r;
                        out_2.append(buf_2.data(), n);
                        if(ec)
                        {
                            if(ec != capy::cond::eof)
                                ec_2 = ec;
                            return true;
                        }
                        return false;
                    }));
            })),
        corosio_exec::make_outcome_receiver(
            corosio_exec::io_scheduler{ioc}, &res_2, on_done));

    // Pattern 3: capy::task<std::error_code> wrapped in corosio_exec::as_sender
    std::string out_3;
    corosio::tcp_socket sock_3(ioc);
    corosio_exec::sender_outcome res_3;

    auto task_3 = [&]() -> capy::task<std::error_code> {
        auto [cec] = co_await sock_3.connect(ep);
        if(cec)
            co_return cec;
        auto [wec, wn] = co_await capy::write(
            sock_3, capy::const_buffer(req_1.data(), req_1.size()));
        if(wec)
            co_return wec;
        char buf[7];
        for(;;)
        {
            auto [rec, rn] = co_await sock_3.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            out_3.append(buf, rn);
            if(rec)
            {
                if(rec == capy::cond::eof)
                    co_return std::error_code{};
                co_return rec;
            }
        }
    };

    auto op_3 = ex::connect(
        ex::starts_on(
            corosio_exec::io_scheduler{ioc},
            corosio_exec::defer_awaitable(task_3)),
        corosio_exec::make_outcome_receiver(
            corosio_exec::io_scheduler{ioc}, &res_3, on_done));

    // Pattern 4: Direct capy::task<> launched via capy::run_async
    std::string out_4;
    corosio::tcp_socket sock_4(ioc);
    std::error_code ec_4{};
    capy::run_async(ioc.get_executor())(
        [](corosio::tcp_socket& s,
           corosio::endpoint dest,
           std::string_view req,
           std::string& dst,
           std::error_code& err,
           auto done_cb) -> capy::task<> {
            auto [cec] = co_await s.connect(dest);
            if(cec)
            {
                err = cec;
                done_cb();
                co_return;
            }
            auto [wec, wn] = co_await capy::write(
                s, capy::const_buffer(req.data(), req.size()));
            if(wec)
            {
                err = wec;
                done_cb();
                co_return;
            }
            char buf[7];
            for(;;)
            {
                auto [rec, rn] = co_await s.read_some(
                    capy::mutable_buffer(buf, sizeof(buf)));
                dst.append(buf, rn);
                if(rec)
                {
                    if(rec != capy::cond::eof)
                        err = rec;
                    break;
                }
            }
            done_cb();
        }(sock_4, ep, req_1, out_4, ec_4, on_done));

    ex::start(op_1);
    ex::start(op_2);
    ex::start(op_3);
    ioc.run();
    srv.join();

    corosio_exec::check(res_1.succeeded && !ec_1);
    corosio_exec::check(res_2.succeeded && !ec_2);
    corosio_exec::check(res_3.succeeded && !res_3.has_error());
    corosio_exec::check(!ec_4);

    std::string_view expected_body = "part1-part2-eof";
    corosio_exec::check(http_body(out_1) == expected_body);
    corosio_exec::check(http_body(out_2) == expected_body);
    corosio_exec::check(http_body(out_3) == expected_body);
    corosio_exec::check(http_body(out_4) == expected_body);

    // Deterministic partial-bytes-with-error verification: simulate a read
    // completing with both 5 payload bytes and connection_reset so all
    // adapters are proven to preserve partial data alongside an error.
    {
        struct partial_error_awaitable
        {
            char* dst;
            std::string_view chunk;
            std::error_code err;

            bool await_ready() noexcept
            {
                std::memcpy(dst, chunk.data(), chunk.size());
                return true;
            }
            bool await_suspend(
                std::coroutine_handle<>, capy::await_context const*) noexcept
            {
                return false;
            }
            capy::results<std::size_t> await_resume() noexcept
            {
                return {err, chunk.size()};
            }
        };

        auto const reset_ec = std::make_error_code(std::errc::connection_reset);

        ioc.restart();

        // Pattern A: out_awaitable preserves 5 bytes and forwards connection_reset
        std::array<char, 8> buf_a{};
        std::size_t n_a = 0;
        auto aw_a = partial_error_awaitable{buf_a.data(), "hello", reset_ec};
        auto out_a = corosio_exec::run_sender(
            ioc,
            corosio_exec::out_awaitable<partial_error_awaitable, std::size_t*>(
                aw_a, &n_a));
        ioc.restart();
        corosio_exec::check(!out_a.succeeded && out_a.ec == reset_ec);
        corosio_exec::check(n_a == 5 && std::string_view(buf_a.data(), n_a) == "hello");

        // Pattern B: as_results_sender delivers {connection_reset, 5} intact
        std::array<char, 8> buf_b{};
        std::string got_b;
        std::error_code got_ec_b{};
        auto out_b = corosio_exec::run_sender(
            ioc,
            corosio_exec::as_results_sender(
                partial_error_awaitable{buf_b.data(), "hello", reset_ec})
            | ex::then([&](capy::results<std::size_t> r) {
                auto [ec, n] = r;
                got_b.assign(buf_b.data(), n);
                got_ec_b = ec;
            }));
        ioc.restart();
        corosio_exec::check(out_b.succeeded && got_ec_b == reset_ec && got_b == "hello");

        // Pattern C: capy::task<std::error_code> via defer_awaitable preserves 5 bytes
        std::array<char, 8> buf_c{};
        std::string got_c;
        auto out_c = corosio_exec::run_sender(
            ioc,
            corosio_exec::defer_awaitable([&]() -> capy::task<std::error_code> {
                auto [ec, n] = co_await partial_error_awaitable{
                    buf_c.data(), "hello", reset_ec};
                got_c.assign(buf_c.data(), n);
                co_return ec;
            }));
        ioc.restart();
        corosio_exec::check(!out_c.succeeded && out_c.ec == reset_ec && got_c == "hello");
    }

    using read_aw_t = decltype(sock_1.read_some(
        capy::mutable_buffer(buf_1.data(), buf_1.size())));
    using out_sender_t = decltype(corosio_exec::async_read_some(
        sock_1, capy::mutable_buffer(buf_1.data(), buf_1.size()), &n_1));
    using res_sender_t = decltype(corosio_exec::as_results_sender(
        sock_2.read_some(capy::mutable_buffer(buf_2.data(), buf_2.size()))));

    std::cout << "[Demo 2c] Lossless (ec, n) across 4 patterns verified "
              << "(sizeof: awaitable=" << sizeof(read_aw_t)
              << "B, async_read_some=" << sizeof(out_sender_t)
              << "B, as_results_sender=" << sizeof(res_sender_t)
              << "B, capy::task<error_code>=" << sizeof(capy::task<std::error_code>)
              << "B)\n";
}

} // namespace

int main(int argc, char* argv[])
{
    bool self_test_only = false;
    std::string url_arg = "http://boost.org/";

    for(int i = 1; i < argc; ++i)
    {
        std::string_view arg(argv[i]);
        if(arg == "--self-test")
        {
            self_test_only = true;
        }
        else if(arg == "--help" || arg == "-h")
        {
            std::cout << "Usage: corosio_example_exec_demo_2 [url | --self-test]\n"
                      << "  Default URL: http://boost.org/\n";
            return EXIT_SUCCESS;
        }
        else if(arg.starts_with('-'))
        {
            std::cerr << "Unknown option: " << arg << "\n";
            return EXIT_FAILURE;
        }
        else
        {
            url_arg = std::string(arg);
        }
    }

    if(!self_test_only)
    {
        auto parsed = parse_http_url(url_arg);
        if(!parsed)
        {
            std::cerr << "Invalid HTTP URL (expected http://host[:port][/path]): "
                      << url_arg << "\n";
            return EXIT_FAILURE;
        }
        run_live_http(*parsed);
    }

    test_loopback_http_and_failures();
    test_lossless_ec_n_patterns();
    return EXIT_SUCCESS;
}
