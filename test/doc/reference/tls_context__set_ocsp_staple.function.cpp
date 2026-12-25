//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Reference example injected into include/boost/corosio/tls_context.hpp's
// documentation for tls_context::set_ocsp_staple, by
// doc/addons/extensions/reference-snippets.lua. The tagged region is what the
// reference renders; scaffolding stays outside the tags.

#include "../doc_warnings.hpp"

#include <boost/corosio/tls_context.hpp>

#include <fstream>
#include <iterator>
#include <string>

namespace corosio = boost::corosio;

namespace {

// tag::set_ocsp_staple[]
// Construct a new server context each time the response is renewed, not a
// copy: copies share their state, and modifying a context after a stream is
// created from it is undefined behavior.
void
staple_the_certificate_status(corosio::tls_context& ctx)
{
    if (auto ec = ctx.use_certificate_chain_file("server-chain.pem"))
        return; // report the error
    if (auto ec = ctx.use_private_key_file(
            "server-key.pem", corosio::tls_file_format::pem))
        return; // report the error

    /* The DER response for the entity certificate, fetched from its
       issuer's OCSP responder before it expires, for example with:

       openssl ocsp -issuer issuer.pem -cert server.pem \
           -CAfile issuer.pem -url http://ocsp.example.com \
           -respout server.ocsp
    */
    std::ifstream in("server.ocsp", std::ios::binary);
    std::string const response(
        (std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (response.empty())
        return; // report the missing response: an empty one staples nothing

    // The server sends the response as is, to each client that asks; it does
    // not check it. A client that requires a staple rejects one that is
    // stale, so renew it well before its nextUpdate time.
    if (auto ec = ctx.set_ocsp_staple(response))
        return; // report the error
}
// end::set_ocsp_staple[]

} // namespace
