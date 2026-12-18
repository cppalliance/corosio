//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Reference example injected into include/boost/corosio/tls_context.hpp's
// documentation for tls_context::set_require_ocsp_staple, by
// doc/addons/extensions/reference-snippets.lua. The tagged region is what the
// reference renders; scaffolding stays outside the tags.

#include "../doc_warnings.hpp"

#include <boost/corosio/tls_context.hpp>

namespace corosio = boost::corosio;

namespace {

// tag::set_require_ocsp_staple[]
// Configure before any stream is created from ctx; modifying a context
// afterwards is undefined behavior.
void
require_a_stapled_status(corosio::tls_context& ctx)
{
    // The staple is checked against these trust anchors: the issuer of the
    // server certificate, or a responder it certified, must chain to one.
    if (auto ec = ctx.load_verify_file("/etc/pki/internal-ca.pem"))
        return; // report the error

    // The staple vouches for a certificate; peer verification makes sure
    // the server that presents it holds the certificate's key.
    if (auto ec = ctx.set_verify_mode(corosio::tls_verify_mode::peer))
        return; // report the error

    // No error code to check: a server that staples nothing, or a response
    // that is revoked, unknown, stale or badly signed, fails the handshake.
    // So does a backend build that cannot check a staple.
    ctx.set_require_ocsp_staple(true);
}
// end::set_require_ocsp_staple[]

} // namespace
