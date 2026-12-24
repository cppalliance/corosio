//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/tls_context.hpp>
#include "detail/context_impl.hpp"

#include <cerrno>
#include <climits>
#include <fstream>
#include <sstream>

namespace boost::corosio {

namespace {

// The TLS libraries take lengths as int (or long, 32 bits on Windows);
// a larger input would be parsed only in part.
std::error_code
check_size(std::string_view data)
{
    if (data.size() > static_cast<std::size_t>(INT_MAX))
        return std::make_error_code(std::errc::value_too_large);
    return {};
}

// Read an entire file in binary mode into `out`, returning ENOENT if it
// cannot be opened. Shared by the file-based credential/trust loaders.
std::error_code
read_file_contents(std::string_view filename, std::string& out)
{
    std::ifstream file(std::string(filename), std::ios::binary);
    if (!file)
        return std::error_code(ENOENT, std::generic_category());

    std::ostringstream ss;
    ss << file.rdbuf();
    std::string contents = ss.str();
    if (auto ec = check_size(contents))
        return ec;
    out = std::move(contents);
    return {};
}

} // namespace

tls_context::tls_context() : impl_(std::make_shared<implementation>()) {}

tls_context::implementation&
tls_context::mutable_impl()
{
    if (!impl_)
        impl_ = std::make_shared<implementation>();
    return *impl_;
}

//
// Credential Loading
//

std::error_code
tls_context::use_certificate(
    std::string_view certificate, tls_file_format format)
{
    if (auto ec = check_size(certificate))
        return ec;
    mutable_impl().entity_certificate = std::string(certificate);
    mutable_impl().entity_cert_format = format;
    return {};
}

std::error_code
tls_context::use_certificate_file(
    std::string_view filename, tls_file_format format)
{
    if (auto ec =
            read_file_contents(filename, mutable_impl().entity_certificate);
        ec)
        return ec;
    mutable_impl().entity_cert_format = format;
    return {};
}

std::error_code
tls_context::use_certificate_chain(std::string_view chain)
{
    if (auto ec = check_size(chain))
        return ec;
    mutable_impl().certificate_chain = std::string(chain);
    return {};
}

std::error_code
tls_context::use_certificate_chain_file(std::string_view filename)
{
    return read_file_contents(filename, mutable_impl().certificate_chain);
}

std::error_code
tls_context::use_private_key(
    std::string_view private_key, tls_file_format format)
{
    if (auto ec = check_size(private_key))
        return ec;
    mutable_impl().private_key        = std::string(private_key);
    mutable_impl().private_key_format = format;
    return {};
}

std::error_code
tls_context::use_private_key_file(
    std::string_view filename, tls_file_format format)
{
    if (auto ec = read_file_contents(filename, mutable_impl().private_key); ec)
        return ec;
    mutable_impl().private_key_format = format;
    return {};
}

std::error_code
tls_context::use_pkcs12(std::string_view data, std::string_view passphrase)
{
    if (auto ec = check_size(data))
        return ec;
    // assign(ptr, len) rather than std::string(string_view): libstdc++'s
    // basic_string(const char*, size_t) computes std::distance(s, s + n),
    // whose one-past-the-end pointer ASan's detect_invalid_pointer_pairs
    // rejects for a global buffer. assign copies without that subtraction.
    mutable_impl().pkcs12_data.assign(data.data(), data.size());
    mutable_impl().pkcs12_password.assign(passphrase.data(), passphrase.size());
    return {};
}

std::error_code
tls_context::use_pkcs12_file(
    std::string_view filename, std::string_view passphrase)
{
    if (auto ec = read_file_contents(filename, mutable_impl().pkcs12_data); ec)
        return ec;
    // assign(ptr, len), not std::string(passphrase): see the note in
    // use_pkcs12.
    mutable_impl().pkcs12_password.assign(passphrase.data(), passphrase.size());
    return {};
}

//
// Trust Anchors
//

std::error_code
tls_context::add_certificate_authority(std::string_view ca)
{
    if (auto ec = check_size(ca))
        return ec;
    mutable_impl().ca_certificates.emplace_back(ca);
    return {};
}

std::error_code
tls_context::load_verify_file(std::string_view filename)
{
    std::string contents;
    if (auto ec = read_file_contents(filename, contents); ec)
        return ec;
    mutable_impl().ca_certificates.push_back(std::move(contents));
    return {};
}

std::error_code
tls_context::add_verify_path(std::string_view path)
{
    mutable_impl().verify_paths.emplace_back(path);
    return {};
}

std::error_code
tls_context::set_default_verify_paths()
{
    mutable_impl().use_default_verify_paths = true;
    return {};
}

//
// Protocol Configuration
//

std::error_code
tls_context::set_min_protocol_version(tls_version v)
{
    mutable_impl().min_version = v;
    return {};
}

std::error_code
tls_context::set_max_protocol_version(tls_version v)
{
    mutable_impl().max_version = v;
    return {};
}

std::error_code
tls_context::set_ciphersuites(std::string_view ciphers)
{
    mutable_impl().ciphersuites = std::string(ciphers);
    return {};
}

std::error_code
tls_context::set_ciphersuites_tls13(std::string_view ciphers)
{
    mutable_impl().ciphersuites_tls13 = std::string(ciphers);
    return {};
}

std::error_code
tls_context::set_alpn(std::initializer_list<std::string_view> protocols)
{
    // Validate before mutating so a bad entry doesn't silently drop part of
    // the list (or wipe a prior valid configuration). A name must be a
    // non-empty token no longer than 255 bytes (the ALPN wire length field)
    // and must not contain a comma (WolfSSL's list separator).
    for (auto const& p : protocols)
        if (p.empty() || p.size() > 255 ||
            p.find(',') != std::string_view::npos)
            return std::make_error_code(std::errc::invalid_argument);

    mutable_impl().alpn_protocols.clear();
    for (auto const& p : protocols)
        mutable_impl().alpn_protocols.emplace_back(p);
    return {};
}

//
// Certificate Verification
//

std::error_code
tls_context::set_verify_mode(tls_verify_mode mode)
{
    mutable_impl().verification_mode = mode;
    return {};
}

std::error_code
tls_context::set_verify_depth(int depth)
{
    mutable_impl().verify_depth = depth;
    return {};
}

void
tls_context::set_servername_callback_impl(
    std::function<bool(std::string_view)> callback)
{
    mutable_impl().servername_callback = std::move(callback);
}

void
tls_context::set_password_callback_impl(
    std::function<std::string(std::size_t, tls_password_purpose)> callback)
{
    mutable_impl().password_callback = std::move(callback);
}

void
tls_context::set_verify_callback_impl(
    std::function<bool(bool, verify_context&)> callback)
{
    mutable_impl().verify_callback = std::move(callback);
}

//
// Revocation Checking
//

std::error_code
tls_context::add_crl(std::string_view crl)
{
    if (auto ec = check_size(crl))
        return ec;
    mutable_impl().crls.emplace_back(crl);
    return {};
}

std::error_code
tls_context::add_crl_file(std::string_view filename)
{
    std::string contents;
    if (auto ec = read_file_contents(filename, contents); ec)
        return ec;
    mutable_impl().crls.push_back(std::move(contents));
    return {};
}

void
tls_context::set_revocation_policy(tls_revocation_policy policy)
{
    mutable_impl().revocation = policy;
}

std::error_code
tls_context::set_ocsp_staple(std::string_view response)
{
    // The limit is the peer's, so it does not depend on the TLS library
    // in use. Over TLS 1.2 the response follows a 1-byte type and a
    // 3-byte length (RFC 6066, section 8), and OpenSSL clients refuse a
    // message body of more than SSL3_RT_MAX_PLAIN_LENGTH, 16384 bytes
    // (max_message_size in ssl/statem/statem_clnt.c). That also keeps the
    // response within the 16-bit length of a TLS 1.3 extension (RFC 8446,
    // section 4.2), past which WolfSSL 5.8.4 overruns its buffer.
    constexpr std::size_t max_ocsp_staple = 16384 - 4;
    if (response.size() > max_ocsp_staple)
        return std::make_error_code(std::errc::value_too_large);
    // assign(ptr, len), not std::string(response): see the note in
    // use_pkcs12.
    mutable_impl().ocsp_staple.assign(response.data(), response.size());
    return {};
}

void
tls_context::set_require_ocsp_staple(bool require)
{
    mutable_impl().require_ocsp_staple = require;
}

} // namespace boost::corosio
