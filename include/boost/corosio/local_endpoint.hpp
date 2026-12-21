//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_LOCAL_ENDPOINT_HPP
#define BOOST_COROSIO_LOCAL_ENDPOINT_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>

#include <boost/capy/results.hpp>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iosfwd>
#include <string_view>
#include <system_error>

namespace boost::corosio {

/** Holds the filesystem path that names a Unix domain socket.

    Stores the path in a fixed-size buffer, avoiding heap
    allocation. The object is trivially copyable.

    Abstract sockets (Linux-only) are represented by paths whose
    first character is '\0'. The full path including the leading
    null byte is stored.

    The library does NOT automatically unlink the socket path on
    close. Callers are responsible for cleanup.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Safe.

    @see @ref boost::corosio::make_local_endpoint
*/
class BOOST_COROSIO_SYMBOL_VISIBLE local_endpoint
{
    struct from_path_t
    {};

    // Callers have already checked the length against max_path_length.
    local_endpoint(from_path_t, std::string_view path) noexcept;

    friend BOOST_COROSIO_DECL capy::results<local_endpoint>
    make_local_endpoint(std::string_view path) noexcept;

public:
    /** Maximum length of a stored path or abstract name, in bytes.

        One less than the platform's `sun_path`, leaving room for a
        terminator: 107 on Linux and Windows, 103 on macOS and the BSDs.
    */
    static constexpr std::size_t max_path_length =
        BOOST_COROSIO_SUN_PATH_SIZE - 1;

private:
    char path_[max_path_length]{};
    std::uint8_t len_ = 0;

public:
    /// Default constructor. Creates an empty (unbound) endpoint.
    local_endpoint() noexcept = default;

    /** Return the socket path.

        For abstract sockets, the returned view includes the
        leading null byte.

        @return A view over the stored path bytes.
    */
    std::string_view path() const noexcept
    {
        return std::string_view(path_, len_);
    }

    /** Check if this is an abstract socket (Linux-only).

        Abstract sockets live in a kernel namespace rather than
        the filesystem. They are identified by a leading null byte
        in the path.

        @return `true` if the path starts with '\\0'.
    */
    bool is_abstract() const noexcept
    {
        return len_ > 0 && path_[0] == '\0';
    }

    /// Return true if the endpoint has no path.
    bool empty() const noexcept
    {
        return len_ == 0;
    }

    /// Compare endpoints for equality.
    friend bool
    operator==(local_endpoint const& a, local_endpoint const& b) noexcept
    {
        return a.len_ == b.len_ && std::memcmp(a.path_, b.path_, a.len_) == 0;
    }

    /** Format the endpoint for stream output.

        Non-abstract paths are printed as-is. Abstract paths
        (leading null byte) are printed as `[abstract:name]`.
        Empty endpoints produce no output.

        The bytes are written unescaped. A peer chooses the name it
        binds, so an endpoint from `remote_endpoint()` or an accepted
        socket may carry newlines or terminal control sequences. Escape
        it before writing it to a log or a terminal.

        @param os The output stream.
        @param ep The endpoint to format.

        @return A reference to @p os.
    */
    friend BOOST_COROSIO_DECL std::ostream&
    operator<<(std::ostream& os, local_endpoint const& ep);

    /// Lexicographic ordering on stored path bytes.
    friend std::strong_ordering
    operator<=>(local_endpoint const& a, local_endpoint const& b) noexcept
    {
        auto common = (std::min)(a.len_, b.len_);
        if (int cmp = std::memcmp(a.path_, b.path_, common); cmp != 0)
            return cmp <=> 0;
        return a.len_ <=> b.len_;
    }
};

/** Make a local endpoint from a filesystem path.

    A path longer than @ref local_endpoint::max_path_length cannot be
    represented in a socket address. Such a path reports
    `errc::filename_too_long` with an empty endpoint.

    @par Example
    @par !example make_local_endpoint

    @param path The socket path; an empty path yields an unbound endpoint.

    @return The error code and the endpoint.
*/
[[nodiscard]] BOOST_COROSIO_DECL capy::results<local_endpoint>
make_local_endpoint(std::string_view path) noexcept;

} // namespace boost::corosio

#endif // BOOST_COROSIO_LOCAL_ENDPOINT_HPP
