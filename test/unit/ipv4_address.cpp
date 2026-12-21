//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Test that header file is self-contained.
#include <boost/corosio/ipv4_address.hpp>

#include <sstream>
#include <string_view>
#include <unordered_set>
#include <system_error>

#include "test_suite.hpp"
#include "must.hpp"

namespace boost::corosio {

struct ipv4_address_test
{
    void testConstruction()
    {
        // Default construction
        {
            ipv4_address a;
            BOOST_TEST(a.is_unspecified());
            BOOST_TEST_EQ(a.to_uint(), 0u);
        }

        // Construct from uint
        {
            ipv4_address a(0x01020304);
            BOOST_TEST_EQ(a.to_uint(), 0x01020304u);
            BOOST_TEST_EQ(a.to_string(), "1.2.3.4");
        }

        // Construct from bytes
        {
            ipv4_address::bytes_type bytes{{192, 168, 1, 1}};
            ipv4_address a(bytes);
            BOOST_TEST_EQ(a.to_string(), "192.168.1.1");
        }

        // Construct from string
        {
            auto a = test::must(make_ipv4_address("10.0.0.1"));
            BOOST_TEST_EQ(a.to_string(), "10.0.0.1");
        }

        // Invalid string reports the parse code
        {
            auto [ec0, v0] = make_ipv4_address("invalid");
            BOOST_TEST(ec0 == std::errc::invalid_argument);
            BOOST_TEST(v0 == ipv4_address{});
            auto [ec1, v1] = make_ipv4_address("256.0.0.1");
            BOOST_TEST(ec1 == std::errc::invalid_argument);
            BOOST_TEST(v1 == ipv4_address{});
            auto [ec2, v2] = make_ipv4_address("1.2.3");
            BOOST_TEST(ec2 == std::errc::invalid_argument);
            BOOST_TEST(v2 == ipv4_address{});
        }
    }

    void testParse()
    {
        // Valid addresses
        auto check_valid = [](std::string_view s, std::uint32_t expected) {
            auto [ec, addr] = make_ipv4_address(s);
            BOOST_TEST(!ec);
            BOOST_TEST_EQ(addr.to_uint(), expected);
        };

        check_valid("0.0.0.0", 0x00000000);
        check_valid("1.2.3.4", 0x01020304);
        check_valid("192.168.1.1", 0xC0A80101);
        check_valid("255.255.255.255", 0xFFFFFFFF);
        check_valid("127.0.0.1", 0x7F000001);

        // Invalid addresses
        auto check_invalid = [](std::string_view s) {
            auto [ec, addr] = make_ipv4_address(s);
            BOOST_TEST(ec == std::errc::invalid_argument);
            // The failure payload is the documented default value.
            BOOST_TEST(addr == ipv4_address());
        };

        check_invalid("");
        check_invalid(".");
        check_invalid("1");
        check_invalid("1.2");
        check_invalid("1.2.3");
        check_invalid("1.2.3.");
        check_invalid("1.2.3.4.");
        check_invalid(".1.2.3.4");
        check_invalid("1..2.3.4");
        check_invalid("256.0.0.0");
        check_invalid("0.256.0.0");
        check_invalid("0.0.256.0");
        check_invalid("0.0.0.256");
        check_invalid("00.0.0.0");   // leading zero
        check_invalid("01.0.0.0");   // leading zero
        check_invalid("1.02.3.4");   // leading zero
        check_invalid("1.2.3.4a");   // trailing garbage
        check_invalid("a1.2.3.4");   // leading garbage
        check_invalid("1.2.3.4.5");  // too many octets
        check_invalid("-1.2.3.4");   // negative
        check_invalid("1000.2.3.4"); // too large
    }

    void testToBytes()
    {
        ipv4_address a(0x01020304);
        auto bytes = a.to_bytes();
        BOOST_TEST_EQ(bytes[0], 1);
        BOOST_TEST_EQ(bytes[1], 2);
        BOOST_TEST_EQ(bytes[2], 3);
        BOOST_TEST_EQ(bytes[3], 4);
    }

    void testToString()
    {
        BOOST_TEST_EQ(ipv4_address(0x00000000).to_string(), "0.0.0.0");
        BOOST_TEST_EQ(ipv4_address(0x01020304).to_string(), "1.2.3.4");
        BOOST_TEST_EQ(ipv4_address(0xFFFFFFFF).to_string(), "255.255.255.255");
        BOOST_TEST_EQ(ipv4_address(0x0A0B0C0D).to_string(), "10.11.12.13");
    }

    void testToBuffer()
    {
        // Binding the constant by reference makes a shared build check
        // that a program can link it.
        BOOST_TEST_EQ(
            ipv4_address::max_str_len,
            std::string_view("255.255.255.255").size());

        char buf[ipv4_address::max_str_len];
        auto sv = ipv4_address(0x01020304).to_buffer(buf, sizeof(buf));
        BOOST_TEST_EQ(sv, "1.2.3.4");
    }

    void testToBufferTooSmallThrows()
    {
        // to_buffer must throw length_error when the buffer is smaller
        // than max_str_len, even if the formatted address would fit.
        char small[4];
        BOOST_TEST_THROWS(
            ipv4_address(0x01020304).to_buffer(small, sizeof(small)),
            std::length_error);
    }

    void testPredicates()
    {
        // Loopback
        BOOST_TEST(ipv4_address(0x7F000001).is_loopback());
        BOOST_TEST(ipv4_address(0x7F000000).is_loopback());
        BOOST_TEST(ipv4_address(0x7FFFFFFF).is_loopback());
        BOOST_TEST(!ipv4_address(0x80000000).is_loopback());

        // Unspecified
        BOOST_TEST(ipv4_address(0x00000000).is_unspecified());
        BOOST_TEST(!ipv4_address(0x00000001).is_unspecified());

        // Multicast (224.0.0.0 - 239.255.255.255)
        BOOST_TEST(ipv4_address(0xE0000000).is_multicast());
        BOOST_TEST(ipv4_address(0xEFFFFFFF).is_multicast());
        BOOST_TEST(!ipv4_address(0xDFFFFFFF).is_multicast());
        BOOST_TEST(!ipv4_address(0xF0000000).is_multicast());
    }

    void testStaticFactories()
    {
        BOOST_TEST(ipv4_address::any().is_unspecified());
        BOOST_TEST_EQ(ipv4_address::any().to_uint(), 0u);

        BOOST_TEST(ipv4_address::loopback().is_loopback());
        BOOST_TEST_EQ(ipv4_address::loopback().to_uint(), 0x7F000001u);

        BOOST_TEST_EQ(ipv4_address::broadcast().to_uint(), 0xFFFFFFFFu);
    }

    void testComparison()
    {
        ipv4_address a1(0x01020304);
        ipv4_address a2(0x01020304);
        ipv4_address a3(0x04030201);

        BOOST_TEST(a1 == a2);
        BOOST_TEST(!(a1 != a2));
        BOOST_TEST(a1 != a3);
        BOOST_TEST(!(a1 == a3));
    }

    void testOrdering()
    {
        ipv4_address a1(0x01020304);
        ipv4_address a2(0x01020304);
        ipv4_address a3(0x04030201);

        BOOST_TEST((a1 <=> a2) == std::strong_ordering::equal);
        BOOST_TEST(a1 < a3);
        BOOST_TEST(a3 > a1);
        BOOST_TEST(a1 <= a2);
        BOOST_TEST(a1 >= a2);

        // Order follows the integer value, most significant octet first
        BOOST_TEST(ipv4_address(0x00000001) < ipv4_address(0x01000000));
        BOOST_TEST(ipv4_address::any() < ipv4_address::loopback());
        BOOST_TEST(ipv4_address::loopback() < ipv4_address::broadcast());
    }

    void testHash()
    {
        // Equal values hash equal
        BOOST_TEST_EQ(
            std::hash<ipv4_address>()(ipv4_address::loopback()),
            std::hash<ipv4_address>()(ipv4_address(0x7F000001)));

        // Usable as an unordered container key
        std::unordered_set<ipv4_address> set;
        set.insert(ipv4_address::any());
        set.insert(ipv4_address::loopback());
        set.insert(ipv4_address::loopback());
        BOOST_TEST_EQ(set.size(), 2u);
        BOOST_TEST(set.contains(ipv4_address::loopback()));
    }

    void testOstream()
    {
        std::ostringstream oss;
        oss << ipv4_address(0xC0A80101);
        BOOST_TEST_EQ(oss.str(), "192.168.1.1");
    }

    void run()
    {
        testConstruction();
        testParse();
        testToBytes();
        testToString();
        testToBuffer();
        testToBufferTooSmallThrows();
        testPredicates();
        testStaticFactories();
        testComparison();
        testOrdering();
        testHash();
        testOstream();
    }
};

TEST_SUITE(ipv4_address_test, "boost.corosio.ipv4_address");

} // namespace boost::corosio
