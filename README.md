| Branch | Docs | GitHub Actions | Drone | Coverage (Linux) | Coverage (macOS) | Coverage (Windows) |
|:---|:---|:---|:---|:---|:---|:---|
| [`master`](https://github.com/cppalliance/corosio/tree/master) | [![Documentation](https://img.shields.io/badge/docs-master-brightgreen.svg)](https://master.corosio.cpp.al/) | [![CI](https://github.com/cppalliance/corosio/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/cppalliance/corosio/actions/workflows/ci.yml?query=branch%3Amaster) | [![Build Status](https://drone.cpp.al/api/badges/cppalliance/corosio/status.svg?ref=refs/heads/master)](https://drone.cpp.al/cppalliance/corosio/branches) | [![Lines](https://gh.cppalliance.org/corosio/master/gcovr-linux/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/master/gcovr-linux/index.html) | [![Lines](https://gh.cppalliance.org/corosio/master/gcovr-macos/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/master/gcovr-macos/index.html) | [![Lines](https://gh.cppalliance.org/corosio/master/gcovr-windows/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/master/gcovr-windows/index.html) |
| [`develop`](https://github.com/cppalliance/corosio/tree/develop) | [![Documentation](https://img.shields.io/badge/docs-develop-brightgreen.svg)](https://develop.corosio.cpp.al/) | [![CI](https://github.com/cppalliance/corosio/actions/workflows/ci.yml/badge.svg?branch=develop)](https://github.com/cppalliance/corosio/actions/workflows/ci.yml?query=branch%3Adevelop) | [![Build Status](https://drone.cpp.al/api/badges/cppalliance/corosio/status.svg?ref=refs/heads/develop)](https://drone.cpp.al/cppalliance/corosio/branches) | [![Lines](https://gh.cppalliance.org/corosio/develop/gcovr-linux/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/develop/gcovr-linux/index.html) | [![Lines](https://gh.cppalliance.org/corosio/develop/gcovr-macos/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/develop/gcovr-macos/index.html) | [![Lines](https://gh.cppalliance.org/corosio/develop/gcovr-windows/badges/coverage-lines.svg)](https://gh.cppalliance.org/corosio/develop/gcovr-windows/index.html) |

# Boost.Corosio

Boost.Corosio is a coroutine-only I/O library for C++20 that provides asynchronous networking primitives with automatic executor affinity propagation. Every operation returns an awaitable that integrates with the _ContextAwaitable_ protocol, ensuring your coroutines resume on the correct executor without manual dispatch.

## Quick Start

### Consume via CMake

Corosio depends on [Capy](https://github.com/cppalliance/capy). Both must
be made available before linking. Use `FetchContent`, `add_subdirectory`,
or `find_package` — declaration order does not matter:

```cmake
include(FetchContent)

FetchContent_Declare(capy
    GIT_REPOSITORY https://github.com/cppalliance/capy.git
    GIT_TAG develop
    GIT_SHALLOW TRUE)
FetchContent_Declare(corosio
    GIT_REPOSITORY https://github.com/cppalliance/corosio.git
    GIT_TAG develop
    GIT_SHALLOW TRUE)

FetchContent_MakeAvailable(capy corosio)

target_link_libraries(my_app Boost::corosio)
```

## Requirements

- CMake 3.14 or later
- C++20 compiler (GCC 12+, Clang 17+, MSVC 14.44+)
- Ninja (recommended) or other CMake generator
- For TLS (optional): OpenSSL 1.1.1c or later, or WolfSSL 5.7.0 or later

## License

Distributed under the Boost Software License, Version 1.0.
(See accompanying file [LICENSE_1_0.txt](LICENSE_1_0.txt) or copy at
https://www.boost.org/LICENSE_1_0.txt)
