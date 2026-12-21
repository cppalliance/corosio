//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_IPV6_ADDRESS_HPP
#define BOOST_COROSIO_IPV6_ADDRESS_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/ipv4_address.hpp>

#include <boost/capy/results.hpp>

#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <string>
#include <string_view>
#include <system_error>

namespace boost::corosio {

/** An IP version 6 style address.

    Objects of this type are used to construct,
    parse, and manipulate IP version 6 addresses.

    @par BNF
    @code
    IPv6address =                            6( h16 ":" ) ls32
                /                       "::" 5( h16 ":" ) ls32
                / [               h16 ] "::" 4( h16 ":" ) ls32
                / [ *1( h16 ":" ) h16 ] "::" 3( h16 ":" ) ls32
                / [ *2( h16 ":" ) h16 ] "::" 2( h16 ":" ) ls32
                / [ *3( h16 ":" ) h16 ] "::"    h16 ":"   ls32
                / [ *4( h16 ":" ) h16 ] "::"              ls32
                / [ *5( h16 ":" ) h16 ] "::"              h16
                / [ *6( h16 ":" ) h16 ] "::"

    ls32        = ( h16 ":" h16 ) / IPv4address
                ; least-significant 32 bits of address

    h16         = 1*4HEXDIG
                ; 16 bits of address represented in hexadecimal

    IPv6addrz   = IPv6address "%" ZoneID
                ; rfc6874: an address qualified by its zone
    @endcode

    The zone accepts a strict decimal interface index on every
    platform; where the platform names interfaces (POSIX), an
    interface name maps through `if_nametoindex`. An unknown name
    or malformed index is a parse error, never a silent zone 0.
    A zone is accepted on any address. The kernel ignores it for a
    destination that is not link-scoped, but it still takes part in
    equality, ordering and hashing. Compare addresses with
    `scope_id()` in mind when matching them against a list.
    Formatting always emits the numeric form (`%2`).

    @par Specification
    @li <a href="https://datatracker.ietf.org/doc/html/rfc4291"
        >IP Version 6 Addressing Architecture (rfc4291)</a>
    @li <a href="https://datatracker.ietf.org/doc/html/rfc3986#section-3.2.2"
        >3.2.2. Host (rfc3986)</a>

    @see
        @ref ipv4_address,
        @ref make_ipv6_address
*/
class BOOST_COROSIO_SYMBOL_VISIBLE ipv6_address
{
    std::array<unsigned char, 16> addr_{};
    std::uint32_t scope_id_ = 0;

public:
    /** The number of characters in the longest possible IPv6 string.

        The longest address body is the IPv4-mapped form
        `ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.255` (45 characters). A
        numeric zone suffix adds up to eleven more (`%4294967295`), for a
        worst case of 56; the constant carries a little slack.
    */
    static constexpr std::size_t max_str_len = 60;

    /** The type used to represent an address as an array of bytes.

        Octets are stored in network byte order.
    */
    using bytes_type = std::array<unsigned char, 16>;

    /** Default constructor.

        Constructs the unspecified address (::).

        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.2"
            >2.5.2. The Unspecified Address</a>

        @see
            @ref is_unspecified
    */
    ipv6_address() = default;

    /** Copy constructor.
    */
    ipv6_address(ipv6_address const&) = default;

    /** Copy assignment.

        @return A reference to this object.
    */
    ipv6_address& operator=(ipv6_address const&) = default;

    /** Construct from an array of bytes.

        This function constructs an address
        from the array in `bytes`, which is
        interpreted in big-endian.

        @param bytes The value to construct from.
        @param scope_id The zone the address belongs to, as an
        interface index; 0 means unscoped.
    */
    BOOST_COROSIO_DECL explicit ipv6_address(
        bytes_type const& bytes, std::uint32_t scope_id = 0) noexcept;

    /** Return the zone the address belongs to.

        Link-local addresses (`fe80::/10`) are unique only per network link,
        so the address bits alone do not identify a destination. The zone —
        an interface index, written with a `%` suffix in text form —
        disambiguates. For global addresses the zone is 0 and has no
        meaning.

        @return The zone as an interface index; 0 if unscoped.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4007"
            >IPv6 Scoped Address Architecture (rfc4007)</a>
    */
    std::uint32_t scope_id() const noexcept
    {
        return scope_id_;
    }

    /** Construct from an IPv4 address.

        This function constructs an IPv6 address
        from the IPv4 address `addr`. The resulting
        address is an IPv4-Mapped IPv6 Address.

        @param addr The address to construct from.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.5.2"
            >2.5.5.2. IPv4-Mapped IPv6 Address (rfc4291)</a>
    */
    BOOST_COROSIO_DECL explicit ipv6_address(ipv4_address const& addr) noexcept;

    /** Return the address as bytes, in network byte order.

        The 16 bytes cannot carry the zone: for a scoped address
        the result identifies the value only together with
        @ref scope_id.

        @return The address as an array of bytes.
    */
    bytes_type to_bytes() const noexcept
    {
        return addr_;
    }

    /** Return the address as a string.

        The returned string does not
        contain surrounding square brackets.

        @par Example
        @par !example to_string

        @return The address as a string.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.2">
            2.2. Text Representation of Addresses (rfc4291)</a>
    */
    BOOST_COROSIO_DECL std::string to_string() const;

    /** Write a string representing the address to a buffer.

        The resulting buffer is not null-terminated.

        @throws std::length_error `dest_size < ipv6_address::max_str_len`

        @param dest The buffer in which to write,
        which must have at least `dest_size` space.

        @param dest_size The size of the output buffer.

        @return The formatted string view.
    */
    BOOST_COROSIO_DECL std::string_view
    to_buffer(char* dest, std::size_t dest_size) const;

    /** Return true if the address is unspecified.

        The address 0:0:0:0:0:0:0:0 is called the
        unspecified address. It indicates the
        absence of an address.

        The address is tested as written. An IPv4-mapped address
        (`::ffff:a.b.c.d`), which a dual-stack socket reports for an
        IPv4 peer, is never unspecified even when the IPv4 address it maps
        is. Check @ref is_v4_mapped and test @ref to_v4 as well before
        relying on this for access control.

        @return `true` if the address is unspecified.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.2">
            2.5.2. The Unspecified Address (rfc4291)</a>
    */
    BOOST_COROSIO_DECL bool is_unspecified() const noexcept;

    /** Return true if the address is a loopback address.

        The unicast address 0:0:0:0:0:0:0:1 is called
        the loopback address. It may be used by a node
        to send an IPv6 packet to itself.

        The address is tested as written. An IPv4-mapped address
        (`::ffff:a.b.c.d`), which a dual-stack socket reports for an
        IPv4 peer, is never loopback even when the IPv4 address it maps
        is. Check @ref is_v4_mapped and test @ref to_v4 as well before
        relying on this for access control.

        @return `true` if the address is a loopback address.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.3">
            2.5.3. The Loopback Address (rfc4291)</a>
    */
    BOOST_COROSIO_DECL bool is_loopback() const noexcept;

    /** Return true if the address is a mapped IPv4 address.

        This address type is used to represent the
        addresses of IPv4 nodes as IPv6 addresses.

        @return `true` if the address is a mapped IPv4 address.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.5.2">
            2.5.5.2. IPv4-Mapped IPv6 Address (rfc4291)</a>
    */
    BOOST_COROSIO_DECL bool is_v4_mapped() const noexcept;

    /** Convert a v4-mapped address to the IPv4 address it maps.

        This is the inverse of the mapping constructor
        `ipv6_address(ipv4_address const&)`: it extracts the low
        32 bits of an IPv4-Mapped IPv6 Address (`::ffff:a.b.c.d`)
        as an `ipv4_address`.

        @throws std::system_error `errc::address_family_not_supported`
        if the address is not v4-mapped.

        @return The mapped IPv4 address.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.5.2">
            2.5.5.2. IPv4-Mapped IPv6 Address (rfc4291)</a>

        @see
            @ref is_v4_mapped
    */
    BOOST_COROSIO_DECL ipv4_address to_v4() const;

    /** Return true if the address is a multicast address.

        IPv6 multicast addresses have the prefix ff00::/8.

        The address is tested as written. An IPv4-mapped address
        (`::ffff:a.b.c.d`), which a dual-stack socket reports for an
        IPv4 peer, is never multicast even when the IPv4 address it maps
        is. Check @ref is_v4_mapped and test @ref to_v4 as well before
        relying on this for access control.

        @return `true` if the address is a multicast address.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.7">
            2.7. Multicast Addresses (rfc4291)</a>
    */
    BOOST_COROSIO_DECL bool is_multicast() const noexcept;

    /** Return true if two addresses are equal.

        Addresses are equal if they have the same bytes and the
        same zone: the same link-local bits on different links are
        different destinations.

        @return `true` if the addresses are equal.
    */
    friend bool
    operator==(ipv6_address const& a1, ipv6_address const& a2) noexcept
    {
        return a1.addr_ == a2.addr_ && a1.scope_id_ == a2.scope_id_;
    }

    /** Order two addresses.

        Establishes a strict total ordering consistent with
        `operator==`: addresses are ordered lexicographically by
        their bytes in network order, then by zone. This makes
        `ipv6_address` usable as a key in ordered containers such
        as `std::map` and `std::set`.

        @return The relative order of `a1` and `a2`.
    */
    friend std::strong_ordering
    operator<=>(ipv6_address const& a1, ipv6_address const& a2) noexcept
    {
        if (auto c = a1.addr_ <=> a2.addr_; c != 0)
            return c;
        return a1.scope_id_ <=> a2.scope_id_;
    }

    /** Return an address object that represents the unspecified address.

        The address 0:0:0:0:0:0:0:0 (::) may be used to bind a socket
        to all available interfaces.

        @return The unspecified address (::).
    */
    static ipv6_address any() noexcept
    {
        return ipv6_address();
    }

    /** Return an address object that represents the loopback address.

        The unicast address 0:0:0:0:0:0:0:1 is called
        the loopback address. It may be used by a node
        to send an IPv6 packet to itself.

        @par Specification
        @li <a href="https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.3">
            2.5.3. The Loopback Address (rfc4291)</a>

        @return The loopback address (::1).
    */
    BOOST_COROSIO_DECL static ipv6_address loopback() noexcept;

    /** Format the address to an output stream.

        This function writes the address to an
        output stream using standard notation.

        @return The output stream, for chaining.

        @param os The output stream to write to.

        @param addr The address to write.
    */
    friend BOOST_COROSIO_DECL std::ostream&
    operator<<(std::ostream& os, ipv6_address const& addr);

private:
    std::size_t print_impl(char* dest) const noexcept;
};

/** Create an IPv6 address from a string.

    This function attempts to parse the string as an IPv6 address. It
    returns an error code if the string holds no valid IPv6 address.

    @par Exception Safety
    Throws nothing.

    @par Specification
    @li <a href="https://datatracker.ietf.org/doc/html/rfc3986#section-3.2.2"
        >3.2.2. Host (rfc3986)</a>

    @param s The string to parse.
    @return The error code, empty on success, and the parsed
        address — default-constructed on failure.
*/
[[nodiscard]] BOOST_COROSIO_DECL capy::results<ipv6_address>
make_ipv6_address(std::string_view s) noexcept;

} // namespace boost::corosio

namespace std {

/// Hash support for `boost::corosio::ipv6_address`.
template<>
struct hash<boost::corosio::ipv6_address>
{
    /// Return the hash of `addr`.
    std::size_t
    operator()(boost::corosio::ipv6_address const& addr) const noexcept
    {
        auto const bytes = addr.to_bytes();
        auto const h     = hash<std::string_view>()(std::string_view(
            reinterpret_cast<char const*>(bytes.data()), bytes.size()));
        // The zone participates in equality, so it must feed the
        // hash; combine so it cannot cancel the byte entropy
        auto const z = hash<std::uint32_t>()(addr.scope_id());
        return h ^ (z + 0x9e3779b9u + (h << 6) + (h >> 2));
    }
};

} // namespace std

#endif
