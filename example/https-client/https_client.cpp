//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio.hpp>
// tag::tls_include[]
#include <boost/corosio/wolfssl_stream.hpp>
// end::tls_include[]
#include <system_error>
#include <boost/capy/task.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/buffers.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/io/write.hpp>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace corosio = boost::corosio;
namespace capy    = boost::capy;
using namespace std::chrono_literals;

// Write text the server chose with control characters escaped, so it
// cannot move the cursor, retitle the terminal or fake earlier output.
void
print_escaped(std::ostream& os, std::string_view s)
{
    static constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : s)
    {
        if (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7f))
            os << static_cast<char>(c);
        else if (c != '\r')
            os << "\\x" << hex[c >> 4] << hex[c & 0xf];
    }
    os << '\n';
}

// The name goes into the Host header and SNI; a character outside a
// plain host name could inject header lines.
bool
valid_hostname(std::string_view s)
{
    if (s.empty() || s.size() > 253)
        return false;
    for (char c : s)
    {
        bool const ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.';
        if (!ok)
            return false;
    }
    return true;
}

std::string
build_request(std::string_view host)
{
    return "GET / HTTP/1.1\r\n"
           "Host: " +
        std::string(host) +
        "\r\n"
        "Connection: close\r\n"
        "\r\n";
}

// tag::tls_client[]
// Coroutine that performs the HTTPS GET request
capy::task<void>
do_request(corosio::tls_stream& stream, std::string_view host)
{
    // Build and send the request
    std::string request = build_request(host);
    if (auto [ec, n] = co_await capy::write(
            stream, capy::const_buffer(request.data(), request.size()));
        ec)
        throw std::system_error(ec);

    // Read the response until EOF, one fixed chunk at a time. The server
    // decides how much it sends and how slowly, so cap the size and bound
    // each read.
    constexpr std::size_t max_response = 1024 * 1024;
    std::string response;
    for (;;)
    {
        char chunk[4096];
        auto [ec, n] = co_await corosio::timeout(
            capy::read(stream, capy::mutable_buffer(chunk, sizeof(chunk))),
            30s);
        response.append(chunk, n);
        if (response.size() > max_response)
            throw std::length_error("response too large");
        if (ec)
        {
            // EOF is expected when the server closes the connection
            if (ec != capy::error::eof)
                throw std::system_error(ec);
            break;
        }
    }

    print_escaped(std::cout, response);
}

// Parent coroutine that creates and connects the socket
capy::task<void>
run_client(
    corosio::io_context& ioc,
    corosio::ipv4_address addr,
    std::uint16_t port,
    std::string_view hostname)
{
    // connect() opens the socket automatically
    corosio::tcp_socket s(ioc);

    // Connect to the server
    if (auto [ec] = co_await s.connect(corosio::endpoint(addr, port)); ec)
        throw std::system_error(ec);

    // Configure TLS context
    corosio::tls_context ctx;
    if (auto ec = ctx.set_default_verify_paths(); ec)
        throw std::system_error(ec);
    if (auto ec = ctx.set_verify_mode(corosio::tls_verify_mode::peer); ec)
        throw std::system_error(ec);

    // tag::tls_wrap[]
    // Wrap the connected socket without taking ownership (pointer form)
    corosio::wolfssl_stream secure(&s, ctx);
    secure.set_hostname(hostname);

    // Perform TLS handshake
    if (auto [ec] = co_await secure.handshake(corosio::tls_role::client); ec)
        throw std::system_error(ec);
    // end::tls_wrap[]

    co_await do_request(secure, hostname);

    if (auto [ec] = co_await secure.shutdown(); ec)
        throw std::system_error(ec);
}
// end::tls_client[]

int
main(int argc, char* argv[])
{
    if (argc < 3 || argc > 4)
    {
        std::cerr << "Usage: https_client <ip-address> <port> [hostname]\n"
                     "Example:\n"
                     "    https_client 35.190.118.110 443 www.boost.org\n";
        return EXIT_FAILURE;
    }

    // Optional hostname for SNI and Host header (defaults to IP if not provided)
    std::string hostname = (argc == 4) ? argv[3] : argv[1];
    if (!valid_hostname(hostname))
    {
        std::cerr << "Invalid hostname: " << hostname << "\n";
        return EXIT_FAILURE;
    }

    // Parse IP address
    auto [aec, addr] = corosio::make_ipv4_address(argv[1]);
    if (aec)
    {
        std::cerr << "Invalid IP address: " << argv[1] << "\n";
        return EXIT_FAILURE;
    }

    // Parse port
    int port_int = std::atoi(argv[2]);
    if (port_int <= 0 || port_int > 65535)
    {
        std::cerr << "Invalid port: " << argv[2] << "\n";
        return EXIT_FAILURE;
    }
    auto port = static_cast<std::uint16_t>(port_int);

    // Create I/O context and run
    try
    {
        corosio::io_context ioc;
        capy::run_async(ioc.get_executor())(
            run_client(ioc, addr, port, hostname));
        ioc.run();
    }
    catch (std::system_error const& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return EXIT_FAILURE;
    }
    catch (std::exception const& e)
    {
        std::cerr << "Error: " << e.what() << "\n";
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
