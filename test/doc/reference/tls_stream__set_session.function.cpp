//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Reference example injected into include/boost/corosio/tls_stream.hpp's
// documentation for tls_stream::set_session, by
// doc/addons/extensions/reference-snippets.lua. The tagged region is what the
// reference renders; scaffolding stays outside the tags.

#include "../doc_warnings.hpp"

#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/tls_session.hpp>
#include <boost/corosio/tls_stream.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <string_view>
#include <utility>

namespace corosio = boost::corosio;
namespace capy    = boost::capy;

namespace {

// tag::set_session[]
// For each connection, construct a corosio::openssl_stream or
// corosio::wolfssl_stream with the same tls_context, and pass it here.
// `saved` keeps the session from one connection to the next.
capy::task<>
fetch(corosio::tls_stream& secure, corosio::tls_session& saved)
{
    secure.set_hostname("api.example.com");

    // Offer the session once only. An observer of the network can link TLS 1.3
    // connections that offer the same one. An empty handle offers none.
    secure.set_session(std::exchange(saved, {}));
    if (auto [ec] = co_await secure.handshake(corosio::tls_role::client); ec)
        co_return; // report the error

    constexpr std::string_view request =
        "GET / HTTP/1.1\r\nHost: api.example.com\r\n\r\n";
    if (auto [ec, n] = co_await capy::write(
            secure, capy::const_buffer(request.data(), request.size()));
        ec)
        co_return; // report the error

    // A TLS 1.3 server sends its sessions after the handshake, and the stream
    // receives them only while it reads. So read first, then take the session.
    char response[4096];
    if (auto [ec, n] = co_await secure.read_some(
            capy::mutable_buffer(response, sizeof(response)));
        ec)
        co_return; // report the error
    saved = secure.session();
}
// end::set_session[]

} // namespace
