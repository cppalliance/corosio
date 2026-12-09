//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_OPEN_FILE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_OPEN_FILE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/config.hpp>

#include <boost/corosio/native/detail/iocp/win_windows.hpp>

#if !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0602)
#error "corosio file I/O requires Windows 8 or later (_WIN32_WINNT >= 0x0602)"
#endif

#include <filesystem>

namespace boost::corosio::detail {

/** Open a file handle for the file services.

    Identification-level quality of service keeps a named-pipe server at
    the path from impersonating the caller. `CreateFileW` takes those
    flags in the same field as the file flags, where
    `SECURITY_SQOS_PRESENT` shares its bit with `FILE_FLAG_OPEN_NO_RECALL`
    and would keep offline or cloud files from being recalled;
    `CreateFile2` takes them in a field of their own.

    @param path The file to open.
    @param access The `GENERIC_*` access rights.
    @param disposition The creation disposition.
    @param flags The `FILE_FLAG_*` flags.

    @return The handle, or `INVALID_HANDLE_VALUE` with the reason in
        `GetLastError()`.
*/
inline HANDLE
win_open_file(
    std::filesystem::path const& path,
    DWORD access,
    DWORD disposition,
    DWORD flags) noexcept
{
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize             = sizeof(params);
    params.dwFileAttributes   = FILE_ATTRIBUTE_NORMAL;
    params.dwFileFlags        = flags;
    params.dwSecurityQosFlags = SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;
    return ::CreateFile2(
        path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, disposition,
        &params);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_OPEN_FILE_HPP
