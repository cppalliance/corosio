//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_PLATFORM_HPP
#define BOOST_COROSIO_DETAIL_PLATFORM_HPP

// Platform feature detection
// Each macro is always defined to either 0 or 1

#ifdef BOOST_COROSIO_MRDOCS

// MrDocs documentation build: enable all backends so every
// platform-specific tag and specialization appears in the
// generated reference.  The native_* headers skip the real
// implementation includes under this guard, so no platform
// system headers are required.
#define BOOST_COROSIO_HAS_IOCP 1
#define BOOST_COROSIO_HAS_EPOLL 1
#define BOOST_COROSIO_HAS_KQUEUE 1
#define BOOST_COROSIO_HAS_SELECT 1
#define BOOST_COROSIO_HAS_URING 1
#define BOOST_COROSIO_POSIX 1

#else // !BOOST_COROSIO_MRDOCS

// IOCP - Windows I/O completion ports
#if defined(_WIN32)
#define BOOST_COROSIO_HAS_IOCP 1
#else
#define BOOST_COROSIO_HAS_IOCP 0
#endif

// epoll - Linux event notification
#if defined(__linux__)
#define BOOST_COROSIO_HAS_EPOLL 1
#else
#define BOOST_COROSIO_HAS_EPOLL 0
#endif

// kqueue - BSD/macOS event notification
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#define BOOST_COROSIO_HAS_KQUEUE 1
#else
#define BOOST_COROSIO_HAS_KQUEUE 0
#endif

// select - POSIX portable (available on all non-Windows)
#if !defined(_WIN32)
#define BOOST_COROSIO_HAS_SELECT 1
#else
#define BOOST_COROSIO_HAS_SELECT 0
#endif

// io_uring - Linux 6.0+ proactor (requires liburing 2.5+ at build time).
#if defined(__linux__) && BOOST_COROSIO_HAVE_LIBURING
#define BOOST_COROSIO_HAS_URING 1
#else
#define BOOST_COROSIO_HAS_URING 0
#endif

// POSIX APIs (signals, resolver, etc.)
#if !defined(_WIN32)
#define BOOST_COROSIO_POSIX 1
#else
#define BOOST_COROSIO_POSIX 0
#endif

// fdatasync availability — Linux and FreeBSD provide it.
// macOS does not have fdatasync; sync_data() falls back to fsync().
// We use platform detection rather than _POSIX_SYNCHRONIZED_IO
// because <unistd.h> may not have been included yet.
#if defined(__linux__) || defined(__FreeBSD__)
#define BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO 1
#else
#define BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO 0
#endif

// pipe2, accept4 and SOCK_CLOEXEC, which set close-on-exec atomically
// so a fork racing descriptor creation cannot leak it into a child.
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define BOOST_COROSIO_HAS_ATOMIC_CLOEXEC 1
#else
#define BOOST_COROSIO_HAS_ATOMIC_CLOEXEC 0
#endif

#endif // BOOST_COROSIO_MRDOCS

// ThreadSanitizer cannot model a standalone std::atomic_thread_fence;
// code that needs a different (stronger) ordering under it checks this.
#if defined(__SANITIZE_THREAD__)
#define BOOST_COROSIO_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define BOOST_COROSIO_TSAN 1
#endif
#endif

#ifndef BOOST_COROSIO_TSAN
#define BOOST_COROSIO_TSAN 0
#endif

// Size of sockaddr_un::sun_path, which bounds a local endpoint's path.
#if defined(__linux__) || defined(_WIN32)
#define BOOST_COROSIO_SUN_PATH_SIZE 108
#else
#define BOOST_COROSIO_SUN_PATH_SIZE 104
#endif

#endif // BOOST_COROSIO_DETAIL_PLATFORM_HPP
