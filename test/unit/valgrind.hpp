//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_TEST_VALGRIND_HPP
#define BOOST_COROSIO_TEST_VALGRIND_HPP

#if !defined(_WIN32)
#include <cstdio>
#include <cstring>
#endif

namespace boost::corosio::test {

// Return true if the process runs under Valgrind. Valgrind always maps
// its preload library, so scanning the map is enough and does not need
// valgrind.h on the include path.
inline bool
running_under_valgrind() noexcept
{
#if defined(_WIN32)
    return false;
#else
    std::FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f)
        return false;
    bool found = false;
    char line[4096];
    while (std::fgets(line, sizeof(line), f))
    {
        if (std::strstr(line, "vgpreload"))
        {
            found = true;
            break;
        }
    }
    std::fclose(f);
    return found;
#endif
}

} // namespace boost::corosio::test

#endif
