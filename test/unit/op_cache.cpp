//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/native/detail/op_cache.hpp>

#include <set>

#include "test_suite.hpp"

using namespace boost::corosio::detail;

namespace {

struct record
{
    int owner;
    int constructed;

    static inline int count = 0;

    explicit record(int o) noexcept : owner(o), constructed(++count) {}

    record(record const&)            = delete;
    record& operator=(record const&) = delete;
};

} // namespace

struct op_cache_test
{
    void testEmbeddedFirst()
    {
        op_cache<record> c(7);
        BOOST_TEST_EQ(c.size(), 1u);
        BOOST_TEST(c.idle());

        record& a = c.acquire(9);
        BOOST_TEST(&a == &c.first());
        BOOST_TEST_EQ(a.owner, 7);
        BOOST_TEST_EQ(c.size(), 1u);
        BOOST_TEST(!c.idle());

        c.release(a);
        BOOST_TEST(c.idle());
        BOOST_TEST(&c.acquire(9) == &c.first());
    }

    void testGrowsWhenAllInUse()
    {
        op_cache<record> c(1);
        record& a = c.acquire(2);
        record& b = c.acquire(2);
        record& d = c.acquire(3);
        BOOST_TEST(&a == &c.first());
        BOOST_TEST(&b != &a);
        BOOST_TEST(&d != &b);
        BOOST_TEST_EQ(b.owner, 2);
        BOOST_TEST_EQ(d.owner, 3);
        BOOST_TEST_EQ(c.size(), 3u);
    }

    void testReusesReleasedRecords()
    {
        op_cache<record> c(1);
        record& a = c.acquire(1);
        record& b = c.acquire(1);
        record& d = c.acquire(1);

        c.release(b);
        c.release(d);
        c.release(a);
        BOOST_TEST(c.idle());

        int const before = record::count;
        std::set<record*> seen;
        seen.insert(&c.acquire(1));
        seen.insert(&c.acquire(1));
        seen.insert(&c.acquire(1));
        BOOST_TEST_EQ(record::count, before);
        BOOST_TEST_EQ(seen.size(), 3u);
        BOOST_TEST(seen.count(&c.first()) == 1);
        BOOST_TEST_EQ(c.size(), 3u);
    }

    void testForEachVisitsAll()
    {
        op_cache<record> c(1);
        record& a = c.acquire(1);
        record& b = c.acquire(1);
        c.release(b);

        std::set<record*> seen;
        c.for_each([&](record& r) { seen.insert(&r); });
        BOOST_TEST_EQ(seen.size(), 2u);
        BOOST_TEST(seen.count(&a) == 1);
        BOOST_TEST(seen.count(&b) == 1);
    }

    void testReleaseAll()
    {
        op_cache<record> c(1);
        c.acquire(1);
        c.acquire(1);
        record& d = c.acquire(1);
        c.release(d);
        BOOST_TEST(!c.idle());

        c.release_all();
        BOOST_TEST(c.idle());
        BOOST_TEST_EQ(c.size(), 3u);

        int const before = record::count;
        std::set<record*> seen;
        for (int i = 0; i < 3; ++i)
            seen.insert(&c.acquire(1));
        BOOST_TEST_EQ(record::count, before);
        BOOST_TEST_EQ(seen.size(), 3u);
    }

    void run()
    {
        testEmbeddedFirst();
        testGrowsWhenAllInUse();
        testReusesReleasedRecords();
        testForEachVisitsAll();
        testReleaseAll();
    }
};

TEST_SUITE(op_cache_test, "boost.corosio.op_cache");
