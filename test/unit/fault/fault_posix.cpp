//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include "fault.hpp"
#include "fault_slot.hpp"

#include <boost/corosio/detail/platform.hpp>
#include <boost/corosio/host_name.hpp>

#if BOOST_COROSIO_HAVE_LIBURING
#include <liburing.h>
#endif

#include <cerrno>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <tuple>
#include <unistd.h>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/event.h>
#endif

#if defined(__APPLE__)
#include <cstdint>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#endif

// Linux-only open flag; folding it to zero keeps the mode test in the
// `open` shadow one expression on every platform.
#if !defined(O_TMPFILE)
#define O_TMPFILE 0
#endif

// Sanitizer runtimes intercept part of the census for their own
// bookkeeping (ASan's thread registry, TSan's happens-before graph).
// When these shadows are linked into the executable they can bind
// ahead of the runtime's interceptors (observed with clang >= 23's
// static ASan runtime: `ASAN_OPTIONS=verbosity=1` reports "failed to
// intercept 'pthread_create'", and the first pthread_join aborts with
// "Joining already joined thread" because the thread was created
// behind the runtime's back). Each sanitizer exports its interceptor
// as `__interceptor_<name>` precisely so an interposer like this one
// can cooperate: chaining into it keeps the bookkeeping intact and
// still reaches libc. The references are weak, so a name the runtime
// does not intercept resolves to null and falls back to the plain
// RTLD_NEXT lookup; in unsanitized builds every reference is null.
#if defined(__linux__)
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define COROSIO_FAULT_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define COROSIO_FAULT_SANITIZER 1
#endif
#endif
#endif
#if !defined(COROSIO_FAULT_SANITIZER)
#define COROSIO_FAULT_SANITIZER 0
#endif

#if COROSIO_FAULT_SANITIZER

// The libc half of the census (the SSL and liburing entries have no
// sanitizer interceptors). A name listed here that the runtime does
// not actually intercept costs nothing: its weak reference is null.
#define COROSIO_FAULT_INTERCEPTED_SYMBOLS(X)                                   \
    X(socket)                                                                  \
    X(socketpair) X(bind) X(listen) X(accept) X(connect) X(getsockname) X(     \
        getpeername) X(getsockopt) X(setsockopt) X(shutdown) X(close) X(read)  \
        X(write) X(readv) X(writev) X(pread64) X(preadv) X(pwritev) X(recv)    \
            X(send) X(recvmsg) X(sendmsg) X(poll) X(pipe) X(pipe2) X(fcntl)    \
                X(ioctl) X(open) X(fstat) X(ftruncate) X(fsync) X(unlink)      \
                    X(sigaction) X(pthread_create) X(getaddrinfo)              \
                        X(freeaddrinfo) X(getnameinfo) X(gethostname)          \
                            X(fdatasync) X(posix_fadvise) X(select) X(accept4) \
                                X(lseek) X(epoll_create1) X(epoll_ctl)         \
                                    X(epoll_wait) X(eventfd) X(timerfd_create) \
                                        X(timerfd_settime) X(__read_chk)       \
                                            X(__recv_chk) X(__recvfrom_chk)    \
                                                X(__poll_chk) X(__pread64_chk) \
                                                    X(__open_2)                \
                                                        X(__gethostname_chk)

// NOLINTNEXTLINE(bugprone-macro-parentheses) — token-paste operand cannot be parenthesized
#define COROSIO_FAULT_DECLARE_INTERCEPTOR(name) \
    extern "C" void __interceptor_##name() __attribute__((weak));
COROSIO_FAULT_INTERCEPTED_SYMBOLS(COROSIO_FAULT_DECLARE_INTERCEPTOR)
#undef COROSIO_FAULT_DECLARE_INTERCEPTOR

namespace {

struct sanitizer_interceptor
{
    char const* name;
    void (*fn)();
};

sanitizer_interceptor const sanitizer_interceptors[] = {
// NOLINTNEXTLINE(bugprone-macro-parentheses) — token-paste operand cannot be parenthesized
#define COROSIO_FAULT_INTERCEPTOR_ENTRY(name) {#name, &__interceptor_##name},
    COROSIO_FAULT_INTERCEPTED_SYMBOLS(COROSIO_FAULT_INTERCEPTOR_ENTRY)
#undef COROSIO_FAULT_INTERCEPTOR_ENTRY
};

} // namespace

#endif // COROSIO_FAULT_SANITIZER

namespace boost::corosio::test::fault {

thread_local cqe_slot tls_cqe;
thread_local sqe_slot tls_sqe;

// The arm machinery lives in fault_arm.cpp; this is the one piece of
// it that has to know what platform it is on.
void
publish_error(int err) noexcept
{
    errno = err;
}

void*
real_symbol(char const* name) noexcept
{
#if COROSIO_FAULT_SANITIZER
    // Chain into the sanitizer's own interceptor when it has one for
    // this name — see the block comment above the table.
    for (auto const& e : sanitizer_interceptors)
        if (e.fn != nullptr && std::strcmp(e.name, name) == 0)
            return reinterpret_cast<void*>(e.fn);
#endif
    void* p = ::dlsym(RTLD_NEXT, name);
    if (!p)
    {
        char msg[160];
        std::snprintf(
            msg, sizeof(msg),
            "fault harness: %s has no implementation behind the shadow", name);
        die(msg);
    }
    return p;
}

namespace {

// Copy the prefix of `in` holding at most `count` bytes into `out`.
// Returns the new iovec count. Corosio never passes more than a
// handful of buffers; 64 is a hard ceiling checked at runtime.
int
truncate_iov(iovec const* in, int n, std::size_t count, iovec* out) noexcept
{
    if (n > 64)
        die("fault harness: iovec count exceeds 64");
    int m = 0;
    for (; m < n && count > 0; ++m)
    {
        out[m] = in[m];
        if (out[m].iov_len > count)
            out[m].iov_len = count;
        count -= out[m].iov_len;
    }
    return m;
}

} // namespace

cqe_fault_scope::cqe_fault_scope(int fd, int opcode, int res)
    : cqe_fault_scope(fd, opcode, res, 0u)
{
}

cqe_fault_scope::cqe_fault_scope(
    int fd, int opcode, int res, unsigned flags_to_clear)
{
    claim_completion_slot(
        tls_cqe,
        "cqe_fault_scope: a completion fault is already armed on this thread");
    tls_cqe.fd          = fd;
    tls_cqe.opcode      = opcode;
    tls_cqe.res         = res;
    tls_cqe.flags_clear = flags_to_clear;
}

sqe_fault_scope::sqe_fault_scope(int opcode, unsigned short ioprio_or)
{
    claim_completion_slot(
        tls_sqe,
        "sqe_fault_scope: a submission fault is already armed on this thread");
    tls_sqe.opcode    = opcode;
    tls_sqe.ioprio_or = ioprio_or;
}

sqe_fault_scope::sqe_fault_scope(int opcode, unsigned short ioprio_or, int fd)
    : sqe_fault_scope(opcode, ioprio_or)
{
    tls_sqe.fd         = fd;
    tls_sqe.replace_fd = true;
}

sqe_fault_scope::~sqe_fault_scope()
{
    release_completion_slot(tls_sqe);
}

bool
sqe_fault_scope::fired() const noexcept
{
    return tls_sqe.fired;
}

cqe_fault_scope::~cqe_fault_scope()
{
    release_completion_slot(tls_cqe);
}

bool
cqe_fault_scope::fired() const noexcept
{
    return tls_cqe.fired;
}

namespace {

// Static, not owned by a hold: a held call can still be leaving it
// when the hold is destroyed.
struct hold_state
{
    std::mutex m;
    std::condition_variable cv;
    bool armed    = false;
    bool held     = false;
    bool released = false;
};

hold_state g_preadv_hold;
hold_state g_pwritev_hold;

void
arm_hold(hold_state& h, char const* name)
{
    std::lock_guard<std::mutex> lock(h.m);
    if (h.armed)
    {
        std::fprintf(stderr, "%s: a hold is already alive\n", name);
        std::abort();
    }
    h.armed    = true;
    h.held     = false;
    h.released = false;
}

void
disarm_hold(hold_state& h)
{
    std::lock_guard<std::mutex> lock(h.m);
    h.armed    = false;
    h.released = true;
    h.cv.notify_all();
}

void
wait_hold(hold_state& h)
{
    std::unique_lock<std::mutex> lock(h.m);
    h.cv.wait(lock, [&] { return h.held; });
}

void
release_hold(hold_state& h)
{
    std::lock_guard<std::mutex> lock(h.m);
    h.released = true;
    h.cv.notify_all();
}

void
hold_if_armed(hold_state& h) noexcept
{
    std::unique_lock<std::mutex> lock(h.m);
    if (!h.armed || h.held)
        return;
    h.held = true;
    h.cv.notify_all();
    h.cv.wait(lock, [&] { return h.released; });
}

} // namespace

preadv_hold::preadv_hold()
{
    arm_hold(g_preadv_hold, "preadv_hold");
}

preadv_hold::~preadv_hold()
{
    disarm_hold(g_preadv_hold);
}

void
preadv_hold::wait_held()
{
    wait_hold(g_preadv_hold);
}

void
preadv_hold::release()
{
    release_hold(g_preadv_hold);
}

pwritev_hold::pwritev_hold()
{
    arm_hold(g_pwritev_hold, "pwritev_hold");
}

pwritev_hold::~pwritev_hold()
{
    disarm_hold(g_pwritev_hold);
}

void
pwritev_hold::wait_held()
{
    wait_hold(g_pwritev_hold);
}

void
pwritev_hold::release()
{
    release_hold(g_pwritev_hold);
}

// Called by the preadv shadow once the real call has returned.
void
hold_preadv_if_armed() noexcept
{
    hold_if_armed(g_preadv_hold);
}

// Called by the pwritev shadow before the real call.
void
hold_pwritev_if_armed() noexcept
{
    hold_if_armed(g_pwritev_hold);
}

} // namespace boost::corosio::test::fault

using namespace boost::corosio::test::fault;

// Each shadow resolves the real function on first use. dlsym may
// allocate, which is fine: malloc is not shadowed.
#define COROSIO_FAULT_REAL(name, sig) \
    static auto const real = reinterpret_cast<sig>(real_symbol(#name))

// glibc marks part of the census __THROW, which C++ reads as noexcept;
// Darwin's headers carry no exception specification at all and a
// redeclaration that adds one is ill-formed, so the spec is per-OS.
#if defined(__linux__)
#define COROSIO_FAULT_NOTHROW noexcept
#else
#define COROSIO_FAULT_NOTHROW
#endif

extern "C" int
socket(int domain, int type, int protocol) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(socket, int (*)(int, int, int));
    if (should_fail(sys::socket))
        return -1;
    return real(domain, type, protocol);
}

// glibc marks part of the census __THROW and leaves the rest with no
// exception spec; the shadow has to match exactly or -Werror rejects
// the redeclaration, so there are two macros rather than one. On
// Darwin COROSIO_FAULT_NOTHROW is empty and the two coincide, since no
// entry point there carries a specification to match.
#define COROSIO_FAULT_HOOK(name, ret, failval, params, args) \
    extern "C" ret name params                               \
    {                                                        \
        COROSIO_FAULT_REAL(name, ret(*) params);             \
        if (should_fail(sys::name))                          \
            return failval;                                  \
        return real args;                                    \
    }

#define COROSIO_FAULT_HOOK_NX(name, ret, failval, params, args) \
    extern "C" ret name params COROSIO_FAULT_NOTHROW            \
    {                                                           \
        COROSIO_FAULT_REAL(name, ret(*) params);                \
        if (should_fail(sys::name))                             \
            return failval;                                     \
        return real args;                                       \
    }

COROSIO_FAULT_HOOK_NX(
    socketpair, int, -1, (int d, int t, int p, int* sv), (d, t, p, sv))
COROSIO_FAULT_HOOK_NX(
    bind, int, -1, (int fd, sockaddr const* a, socklen_t l), (fd, a, l))
COROSIO_FAULT_HOOK_NX(listen, int, -1, (int fd, int n), (fd, n))
COROSIO_FAULT_HOOK(
    accept, int, -1, (int fd, sockaddr* a, socklen_t* l), (fd, a, l))
COROSIO_FAULT_HOOK(
    connect, int, -1, (int fd, sockaddr const* a, socklen_t l), (fd, a, l))
COROSIO_FAULT_HOOK_NX(
    getsockname, int, -1, (int fd, sockaddr* a, socklen_t* l), (fd, a, l))
COROSIO_FAULT_HOOK_NX(
    getpeername, int, -1, (int fd, sockaddr* a, socklen_t* l), (fd, a, l))
COROSIO_FAULT_HOOK_NX(
    getsockopt,
    int,
    -1,
    (int fd, int lv, int on, void* v, socklen_t* l),
    (fd, lv, on, v, l))
COROSIO_FAULT_HOOK_NX(
    setsockopt,
    int,
    -1,
    (int fd, int lv, int on, void const* v, socklen_t l),
    (fd, lv, on, v, l))
COROSIO_FAULT_HOOK_NX(shutdown, int, -1, (int fd, int how), (fd, how))
COROSIO_FAULT_HOOK(close, int, -1, (int fd), (fd))
COROSIO_FAULT_HOOK(poll, int, -1, (pollfd * p, nfds_t n, int t), (p, n, t))
COROSIO_FAULT_HOOK_NX(pipe, int, -1, (int* p), (p))
COROSIO_FAULT_HOOK_NX(fstat, int, -1, (int fd, struct stat* st), (fd, st))
COROSIO_FAULT_HOOK_NX(
    lseek, off_t, -1, (int fd, off_t off, int wh), (fd, off, wh))
COROSIO_FAULT_HOOK_NX(ftruncate, int, -1, (int fd, off_t len), (fd, len))
COROSIO_FAULT_HOOK(fsync, int, -1, (int fd), (fd))
COROSIO_FAULT_HOOK_NX(unlink, int, -1, (char const* p), (p))
COROSIO_FAULT_HOOK_NX(
    sigaction,
    int,
    -1,
    (int sig, struct sigaction const* a, struct sigaction* o),
    (sig, a, o))

// The OpenSSL shadows use opaque pointer signatures: the symbols have
// C linkage, so no OpenSSL headers are needed. They rely on ELF
// strong-symbol interposition, which only libcrypto's own callers reach
// on Linux; macOS's two-level namespace resolves those calls to
// libcrypto directly, so the shadows would never fire and their
// RTLD_NEXT lookup has nothing to bind. Gate them to Linux, where the
// coverage badge is measured; elsewhere hook_is_live reports them not
// live and the TLS fault suite skips.
#if defined(__linux__) || defined(__APPLE__)
extern "C" void*
BIO_new_mem_buf(void const* buf, int len)
{
    COROSIO_FAULT_REAL(BIO_new_mem_buf, void* (*)(void const*, int));
    if (should_fail(sys::BIO_new_mem_buf))
        return nullptr;
    return real(buf, len);
}

extern "C" int
BIO_new_bio_pair(void** b1, std::size_t w1, void** b2, std::size_t w2)
{
    COROSIO_FAULT_REAL(
        BIO_new_bio_pair, int (*)(void**, std::size_t, void**, std::size_t));
    if (should_fail(sys::BIO_new_bio_pair))
        return 0;
    return real(b1, w1, b2, w2);
}

extern "C" void*
SSL_CTX_new(void const* method)
{
    COROSIO_FAULT_REAL(SSL_CTX_new, void* (*)(void const*));
    if (should_fail(sys::SSL_CTX_new))
        return nullptr;
    return real(method);
}

extern "C" void*
SSL_new(void* ctx)
{
    COROSIO_FAULT_REAL(SSL_new, void* (*)(void*));
    if (should_fail(sys::SSL_new))
        return nullptr;
    return real(ctx);
}

extern "C" int
SSL_clear(void* ssl)
{
    COROSIO_FAULT_REAL(SSL_clear, int (*)(void*));
    if (should_fail(sys::SSL_clear))
        return 0;
    return real(ssl);
}

extern "C" int
SSL_set_session(void* ssl, void* session)
{
    COROSIO_FAULT_REAL(SSL_set_session, int (*)(void*, void*));
    if (should_fail(sys::SSL_set_session))
        return 0;
    return real(ssl, session);
}

extern "C" int
X509_STORE_add_cert(void* store, void* x)
{
    COROSIO_FAULT_REAL(X509_STORE_add_cert, int (*)(void*, void*));
    if (should_fail(sys::X509_STORE_add_cert))
        return 0;
    return real(store, x);
}

extern "C" void*
X509_dup(void* x)
{
    COROSIO_FAULT_REAL(X509_dup, void* (*)(void*));
    if (should_fail(sys::X509_dup))
        return nullptr;
    return real(x);
}

extern "C" int
BIO_read(void* bio, void* buf, int len)
{
    COROSIO_FAULT_REAL(BIO_read, int (*)(void*, void*, int));
    if (should_fail(sys::BIO_read))
        return -1;
    return real(bio, buf, len);
}

extern "C" int
BIO_nwrite0(void* bio, char** buf)
{
    COROSIO_FAULT_REAL(BIO_nwrite0, int (*)(void*, char**));
    if (should_fail(sys::BIO_nwrite0))
        return -1;
    return real(bio, buf);
}

extern "C" void*
SSL_get0_param(void* ssl)
{
    COROSIO_FAULT_REAL(SSL_get0_param, void* (*)(void*));
    if (should_fail(sys::SSL_get0_param))
        return nullptr;
    return real(ssl);
}

extern "C" int
X509_VERIFY_PARAM_set1_host(void* p, char const* name, std::size_t namelen)
{
    COROSIO_FAULT_REAL(
        X509_VERIFY_PARAM_set1_host, int (*)(void*, char const*, std::size_t));
    if (should_fail(sys::X509_VERIFY_PARAM_set1_host))
        return 0;
    return real(p, name, namelen);
}
#endif // __linux__ || __APPLE__

// pthread_create reports through its return value, not errno; the
// armed error published to errno is handed back directly, which is
// what turns std::thread's construction into a std::system_error.
extern "C" int
pthread_create(
    pthread_t* t, pthread_attr_t const* a, void* (*fn)(void*), void* arg)
    COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(
        pthread_create,
        int (*)(pthread_t*, pthread_attr_t const*, void* (*)(void*), void*));
    if (should_fail(sys::pthread_create))
        return errno ? errno : EAGAIN;
    return real(t, a, fn, arg);
}
// gethostname arms two ways: fail with the armed errno, or -- via a
// shorten arm -- succeed with a name that fills the buffer without a
// NUL, the truncated form POSIX permits and host_name() must reject.
extern "C" int
gethostname(char* n, size_t l)
{
    COROSIO_FAULT_REAL(gethostname, int (*)(char*, size_t));
    if (should_fail(sys::gethostname))
        return -1;
    std::size_t c;
    if (should_shorten(sys::gethostname, c))
    {
        std::memset(n, 'x', c < l ? c : l);
        return 0;
    }
    return real(n, l);
}

// Linux and FreeBSD both publish these; Darwin has neither, and
// sync_data() lowers to fsync there instead.
#if defined(__linux__) || defined(__FreeBSD__)
COROSIO_FAULT_HOOK(fdatasync, int, -1, (int fd), (fd))

// Return the armed errno directly: this reports failure through the
// return value, not through -1 + errno.
extern "C" int
posix_fadvise(int fd, off_t off, off_t len, int advice) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(posix_fadvise, int (*)(int, off_t, off_t, int));
    if (should_fail(sys::posix_fadvise))
        return errno;
    return real(fd, off, len, advice);
}
#endif

#if defined(__linux__) || defined(__FreeBSD__)
COROSIO_FAULT_HOOK(
    accept4, int, -1, (int fd, sockaddr* a, socklen_t* l, int f), (fd, a, l, f))
COROSIO_FAULT_HOOK_NX(pipe2, int, -1, (int* p, int f), (p, f))
#endif

#if defined(__linux__)
COROSIO_FAULT_HOOK_NX(epoll_create1, int, -1, (int f), (f))
COROSIO_FAULT_HOOK_NX(
    epoll_ctl,
    int,
    -1,
    (int ep, int op, int fd, epoll_event* ev),
    (ep, op, fd, ev))
COROSIO_FAULT_HOOK(
    epoll_wait,
    int,
    -1,
    (int ep, epoll_event* ev, int n, int t),
    (ep, ev, n, t))
COROSIO_FAULT_HOOK_NX(eventfd, int, -1, (unsigned v, int f), (v, f))
COROSIO_FAULT_HOOK_NX(timerfd_create, int, -1, (int c, int f), (c, f))
COROSIO_FAULT_HOOK_NX(
    timerfd_settime,
    int,
    -1,
    (int fd, int f, itimerspec const* n, itimerspec* o),
    (fd, f, n, o))
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
COROSIO_FAULT_HOOK(kqueue, int, -1, (), ())
// Hand-written rather than COROSIO_FAULT_HOOK: a registration and a
// wait are the same symbol, so the changelist is the only thing that
// tells them apart. All arms are consulted on every call so their
// counters stay in step whichever one fires.
extern "C" int
kevent(
    int kq,
    struct kevent const* ch,
    int nch,
    struct kevent* ev,
    int nev,
    timespec const* ts)
{
    COROSIO_FAULT_REAL(
        kevent,
        int (*)(
            int, struct kevent const*, int, struct kevent*, int,
            timespec const*));
    bool adds = false;
    for (int i = 0; i < nch; ++i)
    {
        if (ch[i].flags & EV_ADD)
            adds = true;
    }
    // A call that satisfies several arms fails once: the plain kevent arm
    // publishes last, so its errno is the one the caller sees.
    bool const fail_add  = adds && should_fail(sys::kevent_register);
    bool const fail_wait = nch == 0 && nev > 0 && should_fail(sys::kevent_wait);
    bool const fail_any  = should_fail(sys::kevent);
    if (fail_add || fail_wait || fail_any)
        return -1;
    return real(kq, ch, nch, ev, nev, ts);
}
#endif

#if defined(__APPLE__)
// Darwin's scheduler calls kevent64 (see kqueue_call); it answers to
// the same arms as kevent, so tests arm `kevent` on either OS.
extern "C" int
kevent64(
    int kq,
    struct kevent64_s const* ch,
    int nch,
    struct kevent64_s* ev,
    int nev,
    unsigned flags,
    timespec const* ts)
{
    COROSIO_FAULT_REAL(
        kevent64,
        int (*)(
            int, struct kevent64_s const*, int, struct kevent64_s*, int,
            unsigned, timespec const*));
    bool adds = false;
    for (int i = 0; i < nch; ++i)
    {
        if (ch[i].flags & EV_ADD)
            adds = true;
    }
    bool const fail_add  = adds && should_fail(sys::kevent_register);
    bool const fail_wait = nch == 0 && nev > 0 && should_fail(sys::kevent_wait);
    bool const fail_any  = should_fail(sys::kevent);
    if (fail_add || fail_wait || fail_any)
        return -1;
    return real(kq, ch, nch, ev, nev, flags, ts);
}
#endif

#if defined(__APPLE__)
// Darwin's <sys/select.h> spells select as `select$DARWIN_EXTSN` under
// _DARWIN_C_SOURCE and plain `_select` otherwise, and each corosio
// translation unit picks its spelling independently of this one.
// Defining both by asm label shadows the call either way; the plain
// COROSIO_FAULT_HOOK cannot, because the header's own asm label would
// rename it to whichever single spelling this file happens to see.
// The library references the plain spelling today, so the suffixed one
// is a census alias rather than a symbol anything binds to.
extern "C"
{
    int corosio_fault_select(int, fd_set*, fd_set*, fd_set*, timeval*) __asm__(
        "_select");
    int corosio_fault_select_extsn(
        int,
        fd_set*,
        fd_set*,
        fd_set*,
        timeval*) __asm__("_select$DARWIN_EXTSN");
}

namespace {

using select_fn = int (*)(int, fd_set*, fd_set*, fd_set*, timeval*);

// libSystem exports both spellings, but only the plain one is
// guaranteed; fall back so a missing alias cannot leave `real` null.
select_fn
real_select(char const* name) noexcept
{
    auto p = reinterpret_cast<select_fn>(::dlsym(RTLD_NEXT, name));
    if (!p)
        p = reinterpret_cast<select_fn>(real_symbol("select"));
    return p;
}

} // namespace

extern "C" int
corosio_fault_select(int n, fd_set* r, fd_set* w, fd_set* e, timeval* t)
{
    static auto const real = real_select("select");
    if (should_fail(sys::select))
        return -1;
    return real(n, r, w, e, t);
}

extern "C" int
corosio_fault_select_extsn(int n, fd_set* r, fd_set* w, fd_set* e, timeval* t)
{
    static auto const real = real_select("select$DARWIN_EXTSN");
    if (should_fail(sys::select))
        return -1;
    return real(n, r, w, e, t);
}
#else
COROSIO_FAULT_HOOK(
    select,
    int,
    -1,
    (int n, fd_set* r, fd_set* w, fd_set* e, timeval* t),
    (n, r, w, e, t))
#endif

// Both report failure through the return value, not -1 + errno.
extern "C" int
getaddrinfo(
    char const* node,
    char const* service,
    addrinfo const* hints,
    addrinfo** res)
{
    COROSIO_FAULT_REAL(
        getaddrinfo,
        int (*)(char const*, char const*, addrinfo const*, addrinfo**));
    if (should_fail(sys::getaddrinfo))
        return errno;
    return real(node, service, hints, res);
}

// No failure mode of its own: swallowing the release would leak the
// list the lookup allocated. The arm still counts the call, which is
// what a census of the resolver's teardown path needs.
extern "C" void
freeaddrinfo(addrinfo* ai) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(freeaddrinfo, void (*)(addrinfo*));
    std::ignore = should_fail(sys::freeaddrinfo);
    real(ai);
}

// FreeBSD sizes the host and service buffers with size_t where glibc
// and Darwin spell them socklen_t; the shadow has to match its own
// header exactly or the redeclaration is rejected.
#if defined(__FreeBSD__)
#define COROSIO_FAULT_NI_LEN size_t
#else
#define COROSIO_FAULT_NI_LEN socklen_t
#endif

extern "C" int
getnameinfo(
    sockaddr const* sa,
    socklen_t salen,
    char* host,
    COROSIO_FAULT_NI_LEN hostlen,
    char* serv,
    COROSIO_FAULT_NI_LEN servlen,
    int flags)
{
    COROSIO_FAULT_REAL(
        getnameinfo,
        int (*)(
            sockaddr const*, socklen_t, char*, COROSIO_FAULT_NI_LEN, char*,
            COROSIO_FAULT_NI_LEN, int));
    if (should_fail(sys::getnameinfo))
        return errno;
    return real(sa, salen, host, hostlen, serv, servlen, flags);
}

extern "C" int
fcntl(int fd, int cmd, ...)
{
    COROSIO_FAULT_REAL(fcntl, int (*)(int, int, ...));
    va_list ap;
    va_start(ap, cmd);
    // Every corosio use passes an int or nothing; a long covers both on
    // the SysV and AAPCS64 ABIs.
    long arg = va_arg(ap, long);
    va_end(ap);
    if (should_fail(sys::fcntl))
        return -1;
    return real(fd, cmd, arg);
}

extern "C" int
ioctl(int fd, unsigned long req, ...) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(ioctl, int (*)(int, unsigned long, ...));
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (should_fail(sys::ioctl))
        return -1;
    return real(fd, req, arg);
}

extern "C" int
open(char const* path, int flags, ...)
{
    COROSIO_FAULT_REAL(open, int (*)(char const*, int, ...));
    unsigned mode = 0;
    if (flags & (O_CREAT | O_TMPFILE))
    {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned);
        va_end(ap);
    }
    if (should_fail(sys::open))
        return -1;
    return real(path, flags, mode);
}

// The byte-moving census entries additionally consult should_shorten:
// a shortened call still reaches the real function, clamped to the
// armed count, so bytes genuinely move instead of being dropped.
extern "C" ssize_t
read(int fd, void* b, size_t n)
{
    COROSIO_FAULT_REAL(read, ssize_t (*)(int, void*, size_t));
    if (should_fail(sys::read))
        return -1;
    std::size_t c;
    if (should_shorten(sys::read, c))
        return c == 0 ? 0 : real(fd, b, c < n ? c : n);
    return real(fd, b, n);
}

extern "C" ssize_t
write(int fd, void const* b, size_t n)
{
    COROSIO_FAULT_REAL(write, ssize_t (*)(int, void const*, size_t));
    if (should_fail(sys::write))
        return -1;
    std::size_t c;
    if (should_shorten(sys::write, c))
        return c == 0 ? 0 : real(fd, b, c < n ? c : n);
    return real(fd, b, n);
}

// Defined everywhere though only the kqueue write policy calls it; a
// shadow nothing references costs one forward on the rare libc caller.
extern "C" ssize_t
writev(int fd, iovec const* v, int n)
{
    COROSIO_FAULT_REAL(writev, ssize_t (*)(int, iovec const*, int));
    if (should_fail(sys::writev))
        return -1;
    std::size_t c;
    if (should_shorten(sys::writev, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t));
    }
    return real(fd, v, n);
}

extern "C" ssize_t
recv(int fd, void* b, size_t n, int f)
{
    COROSIO_FAULT_REAL(recv, ssize_t (*)(int, void*, size_t, int));
    if (should_fail(sys::recv))
        return -1;
    std::size_t c;
    if (should_shorten(sys::recv, c))
        return c == 0 ? 0 : real(fd, b, c < n ? c : n, f);
    return real(fd, b, n, f);
}

extern "C" ssize_t
send(int fd, void const* b, size_t n, int f)
{
    COROSIO_FAULT_REAL(send, ssize_t (*)(int, void const*, size_t, int));
    if (should_fail(sys::send))
        return -1;
    std::size_t c;
    if (should_shorten(sys::send, c))
        return c == 0 ? 0 : real(fd, b, c < n ? c : n, f);
    return real(fd, b, n, f);
}

extern "C" ssize_t
readv(int fd, iovec const* v, int n)
{
    COROSIO_FAULT_REAL(readv, ssize_t (*)(int, iovec const*, int));
    if (should_fail(sys::readv))
        return -1;
    std::size_t c;
    if (should_shorten(sys::readv, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t));
    }
    return real(fd, v, n);
}

extern "C" ssize_t
preadv(int fd, iovec const* v, int n, off_t o)
{
    COROSIO_FAULT_REAL(preadv, ssize_t (*)(int, iovec const*, int, off_t));
    if (should_fail(sys::preadv))
        return -1;
    std::size_t c;
    if (should_shorten(sys::preadv, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t), o);
    }
    ssize_t const r = real(fd, v, n, o);
    int const err   = errno;
    hold_preadv_if_armed();
    errno = err;
    return r;
}

extern "C" ssize_t
pwritev(int fd, iovec const* v, int n, off_t o)
{
    COROSIO_FAULT_REAL(pwritev, ssize_t (*)(int, iovec const*, int, off_t));
    hold_pwritev_if_armed();
    if (should_fail(sys::pwritev))
        return -1;
    std::size_t c;
    if (should_shorten(sys::pwritev, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t), o);
    }
    return real(fd, v, n, o);
}

#if defined(__GLIBC__) && !defined(__OFF_T_MATCHES_OFF64_T)
// A 32-bit off_t: the library calls the *64 spellings instead
// (large_file.hpp), and each shares the arm of its plain name.
extern "C" ssize_t
preadv64(int fd, iovec const* v, int n, off64_t o)
{
    COROSIO_FAULT_REAL(preadv64, ssize_t (*)(int, iovec const*, int, off64_t));
    if (should_fail(sys::preadv))
        return -1;
    std::size_t c;
    if (should_shorten(sys::preadv, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t), o);
    }
    ssize_t const r = real(fd, v, n, o);
    int const err   = errno;
    hold_preadv_if_armed();
    errno = err;
    return r;
}

extern "C" ssize_t
pwritev64(int fd, iovec const* v, int n, off64_t o)
{
    COROSIO_FAULT_REAL(pwritev64, ssize_t (*)(int, iovec const*, int, off64_t));
    hold_pwritev_if_armed();
    if (should_fail(sys::pwritev))
        return -1;
    std::size_t c;
    if (should_shorten(sys::pwritev, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        return real(fd, t, truncate_iov(v, n, c, t), o);
    }
    return real(fd, v, n, o);
}

extern "C" int
fstat64(int fd, struct stat64* st) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(fstat64, int (*)(int, struct stat64*));
    if (should_fail(sys::fstat))
        return -1;
    return real(fd, st);
}

extern "C" int
ftruncate64(int fd, off64_t len) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(ftruncate64, int (*)(int, off64_t));
    if (should_fail(sys::ftruncate))
        return -1;
    return real(fd, len);
}

extern "C" off64_t
lseek64(int fd, off64_t off, int wh) COROSIO_FAULT_NOTHROW
{
    COROSIO_FAULT_REAL(lseek64, off64_t (*)(int, off64_t, int));
    if (should_fail(sys::lseek))
        return -1;
    return real(fd, off, wh);
}
#endif

extern "C" ssize_t
recvmsg(int fd, msghdr* m, int f)
{
    COROSIO_FAULT_REAL(recvmsg, ssize_t (*)(int, msghdr*, int));
    if (should_fail(sys::recvmsg))
        return -1;
    std::size_t c;
    if (should_shorten(sys::recvmsg, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        msghdr mh         = *m;
        mh.msg_iov        = t;
        mh.msg_iovlen     = truncate_iov(m->msg_iov, (int)m->msg_iovlen, c, t);
        ssize_t r         = real(fd, &mh, f);
        m->msg_namelen    = mh.msg_namelen;
        m->msg_flags      = mh.msg_flags;
        m->msg_controllen = mh.msg_controllen;
        return r;
    }
    return real(fd, m, f);
}

extern "C" ssize_t
sendmsg(int fd, msghdr const* m, int f)
{
    COROSIO_FAULT_REAL(sendmsg, ssize_t (*)(int, msghdr const*, int));
    if (should_fail(sys::sendmsg))
        return -1;
    std::size_t c;
    if (should_shorten(sys::sendmsg, c))
    {
        if (c == 0)
            return 0;
        iovec t[64];
        msghdr mh     = *m;
        mh.msg_iov    = t;
        mh.msg_iovlen = truncate_iov(m->msg_iov, (int)m->msg_iovlen, c, t);
        return real(fd, &mh, f);
    }
    return real(fd, m, f);
}

#if defined(__linux__)
// _FORTIFY_SOURCE routes these through the *_chk entry points, which
// would otherwise reach libc's read/recv/poll directly.
extern "C" ssize_t
__read_chk(int fd, void* b, size_t n, size_t)
{
    return ::read(fd, b, n);
}

extern "C" ssize_t
__recv_chk(int fd, void* b, size_t n, size_t, int f)
{
    return ::recv(fd, b, n, f);
}

extern "C" ssize_t
__recvfrom_chk(
    int fd, void* b, size_t n, size_t, int f, sockaddr* a, socklen_t* l)
{
    COROSIO_FAULT_REAL(
        recvfrom, ssize_t (*)(int, void*, size_t, int, sockaddr*, socklen_t*));
    if (should_fail(sys::recv))
        return -1;
    return real(fd, b, n, f, a, l);
}

extern "C" int
__poll_chk(pollfd* p, nfds_t n, int t, size_t)
{
    return ::poll(p, n, t);
}

extern "C" ssize_t
__pread64_chk(int fd, void* b, size_t n, off64_t o, size_t)
{
    COROSIO_FAULT_REAL(pread64, ssize_t (*)(int, void*, size_t, off64_t));
    if (should_fail(sys::read))
        return -1;
    return real(fd, b, n, o);
}

// __open_2 is called with the mode omitted, but our `open` shadow is
// variadic and reads a mode via va_arg when O_CREAT/O_TMPFILE is set;
// passing an explicit dummy 0 keeps that read well-defined instead of
// pulling an unsupplied argument. glibc's own __open_2 aborts if
// O_CREAT is set without a mode — no corosio call site does that.
extern "C" int
__open_2(char const* path, int flags)
{
    return ::open(path, flags, 0);
}

extern "C" int
__gethostname_chk(char* b, size_t n, size_t) noexcept
{
    return ::gethostname(b, n);
}
#endif

namespace boost::corosio::test::fault {

#if defined(__APPLE__)
namespace {

// dyld's index for the loaded corosio dylib, or -1 in a static build.
// Taking the address of a dylib function from the executable can yield
// a stub in this image, so dladdr reports both addresses in the same
// image and cannot tell a shared build from a static one; ask dyld
// directly instead. Index 0 is the executable, and only a leading
// basename counts: a static build whose own path happens to contain
// the library name must not read as shared.
int
corosio_image_index() noexcept
{
    // The main library only: the char after the prefix must be '.',
    // so the openssl/wolfssl satellite dylibs (which share the prefix
    // but import no libc socket family) are not mistaken for it.
    static constexpr char prefix[] = "libboost_corosio";
    for (std::uint32_t i = 1, n = ::_dyld_image_count(); i < n; ++i)
    {
        char const* path = ::_dyld_get_image_name(i);
        if (!path)
            continue;
        char const* slash = std::strrchr(path, '/');
        char const* base  = slash ? slash + 1 : path;
        if (std::strncmp(base, prefix, sizeof(prefix) - 1) == 0 &&
            base[sizeof(prefix) - 1] == '.')
            return static_cast<int>(i);
    }
    return -1;
}

// dyld's index for the loaded OpenSSL satellite dylib, or -1 when the
// engine is not linked into this process.
int
corosio_openssl_image_index() noexcept
{
    static constexpr char prefix[] = "libboost_corosio_openssl";
    for (std::uint32_t i = 1, n = ::_dyld_image_count(); i < n; ++i)
    {
        char const* path = ::_dyld_get_image_name(i);
        if (!path)
            continue;
        char const* slash = std::strrchr(path, '/');
        char const* base  = slash ? slash + 1 : path;
        if (std::strncmp(base, prefix, sizeof(prefix) - 1) == 0 &&
            base[sizeof(prefix) - 1] == '.')
            return static_cast<int>(i);
    }
    return -1;
}

} // namespace
#endif

bool
corosio_is_shared() noexcept
{
#if defined(__APPLE__)
    return corosio_image_index() >= 0;
#else
    Dl_info lib{}, exe{};
    // host_name is an ordinary exported corosio function; the hook
    // lives in the executable by construction.
    ::dladdr(reinterpret_cast<void const*>(&boost::corosio::host_name), &lib);
    ::dladdr(reinterpret_cast<void const*>(&::socket), &exe);
    return lib.dli_fbase != exe.dli_fbase;
#endif
}

namespace {

struct census_entry
{
    char const* name;
    void const* hook;
    // The enumerator a test arms to reach this shadow, or count_ for a
    // second spelling of a symbol that already has one.
    sys id;
};

#define COROSIO_FAULT_CENSUS(name) \
    {#name, reinterpret_cast<void const*>(&::name), sys::name}

// A second spelling (the glibc fortify wrappers, the Darwin `$`
// suffixes) shares the arm of the name it wraps, so it carries no
// enumerator of its own.
#define COROSIO_FAULT_CENSUS_ALIAS(name) \
    {#name, reinterpret_cast<void const*>(&::name), sys::count_}

} // namespace

#if defined(__linux__)
// Not declared by any header we include in a non-fortified build (glibc
// only exposes these under __USE_FORTIFY_LEVEL > 0); the definitions
// above are the only declaration these need.
extern "C" ssize_t __read_chk(int, void*, size_t, size_t);
extern "C" ssize_t __recv_chk(int, void*, size_t, size_t, int);
extern "C" ssize_t
__recvfrom_chk(int, void*, size_t, size_t, int, sockaddr*, socklen_t*);
extern "C" int __poll_chk(pollfd*, nfds_t, int, size_t);
extern "C" ssize_t __pread64_chk(int, void*, size_t, off64_t, size_t);
extern "C" int __open_2(char const*, int);
extern "C" int __gethostname_chk(char*, size_t, size_t) noexcept;
#endif

namespace {

// One entry per OS symbol the library is expected to reference on this
// platform, read off `nm -u` of the built library. It is the ledger the
// shared-build readback checks, so a symbol no backend here calls does
// not belong in it even when the shadow exists: the Darwin build never
// seeks with lseek, and the epoll/timerfd/eventfd family and the glibc
// fortify aliases have no Darwin counterpart at all.
[[maybe_unused]] census_entry const census[] = {
    COROSIO_FAULT_CENSUS(socket),
    COROSIO_FAULT_CENSUS(socketpair),
    COROSIO_FAULT_CENSUS(bind),
    COROSIO_FAULT_CENSUS(listen),
    COROSIO_FAULT_CENSUS(accept),
    COROSIO_FAULT_CENSUS(connect),
    COROSIO_FAULT_CENSUS(getsockname),
    COROSIO_FAULT_CENSUS(getpeername),
    COROSIO_FAULT_CENSUS(getsockopt),
    COROSIO_FAULT_CENSUS(setsockopt),
    COROSIO_FAULT_CENSUS(shutdown),
    COROSIO_FAULT_CENSUS(close),
    COROSIO_FAULT_CENSUS(read),
    COROSIO_FAULT_CENSUS(write),
    COROSIO_FAULT_CENSUS(readv),
    COROSIO_FAULT_CENSUS(preadv),
    COROSIO_FAULT_CENSUS(pwritev),
    COROSIO_FAULT_CENSUS(recv),
    COROSIO_FAULT_CENSUS(send),
    COROSIO_FAULT_CENSUS(recvmsg),
    COROSIO_FAULT_CENSUS(sendmsg),
    COROSIO_FAULT_CENSUS(poll),
    COROSIO_FAULT_CENSUS(pipe),
    COROSIO_FAULT_CENSUS(fcntl),
    COROSIO_FAULT_CENSUS(ioctl),
    COROSIO_FAULT_CENSUS(open),
    COROSIO_FAULT_CENSUS(fstat),
    COROSIO_FAULT_CENSUS(ftruncate),
    COROSIO_FAULT_CENSUS(fsync),
    COROSIO_FAULT_CENSUS(unlink),
    COROSIO_FAULT_CENSUS(sigaction),
    COROSIO_FAULT_CENSUS(pthread_create),
#if defined(__linux__) || defined(__APPLE__)
    COROSIO_FAULT_CENSUS(BIO_new_mem_buf),
    COROSIO_FAULT_CENSUS(BIO_new_bio_pair),
    COROSIO_FAULT_CENSUS(SSL_CTX_new),
    COROSIO_FAULT_CENSUS(SSL_new),
    COROSIO_FAULT_CENSUS(SSL_clear),
    COROSIO_FAULT_CENSUS(SSL_set_session),
    COROSIO_FAULT_CENSUS(X509_STORE_add_cert),
    COROSIO_FAULT_CENSUS(X509_dup),
    COROSIO_FAULT_CENSUS(BIO_read),
    COROSIO_FAULT_CENSUS(BIO_nwrite0),
    COROSIO_FAULT_CENSUS(SSL_get0_param),
    COROSIO_FAULT_CENSUS(X509_VERIFY_PARAM_set1_host),
#endif // __linux__ || __APPLE__
    COROSIO_FAULT_CENSUS(getaddrinfo),
    COROSIO_FAULT_CENSUS(freeaddrinfo),
    COROSIO_FAULT_CENSUS(getnameinfo),
    COROSIO_FAULT_CENSUS(gethostname),
#if defined(__linux__) || defined(__FreeBSD__)
    COROSIO_FAULT_CENSUS(fdatasync),
    COROSIO_FAULT_CENSUS(posix_fadvise),
#endif
// Darwin spells select with an asm label and gets its two aliases
// below instead of the plain name.
#if !defined(__APPLE__)
    COROSIO_FAULT_CENSUS(select),
#endif
#if defined(__linux__) || defined(__FreeBSD__)
    COROSIO_FAULT_CENSUS(accept4),
    COROSIO_FAULT_CENSUS(pipe2),
#endif
#if defined(__linux__)
    COROSIO_FAULT_CENSUS(lseek),
    COROSIO_FAULT_CENSUS(epoll_create1),
    COROSIO_FAULT_CENSUS(epoll_ctl),
    COROSIO_FAULT_CENSUS(epoll_wait),
    COROSIO_FAULT_CENSUS(eventfd),
    COROSIO_FAULT_CENSUS(timerfd_create),
    COROSIO_FAULT_CENSUS(timerfd_settime),
    COROSIO_FAULT_CENSUS_ALIAS(__read_chk),
    COROSIO_FAULT_CENSUS_ALIAS(__recv_chk),
    COROSIO_FAULT_CENSUS_ALIAS(__recvfrom_chk),
    COROSIO_FAULT_CENSUS_ALIAS(__poll_chk),
    COROSIO_FAULT_CENSUS_ALIAS(__pread64_chk),
#if defined(__GLIBC__) && !defined(__OFF_T_MATCHES_OFF64_T)
    COROSIO_FAULT_CENSUS_ALIAS(preadv64),
    COROSIO_FAULT_CENSUS_ALIAS(pwritev64),
    COROSIO_FAULT_CENSUS_ALIAS(fstat64),
    COROSIO_FAULT_CENSUS_ALIAS(ftruncate64),
    COROSIO_FAULT_CENSUS_ALIAS(lseek64),
#endif
    COROSIO_FAULT_CENSUS_ALIAS(__open_2),
    COROSIO_FAULT_CENSUS_ALIAS(__gethostname_chk),
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
    COROSIO_FAULT_CENSUS(writev),
    COROSIO_FAULT_CENSUS(kqueue),
#endif
#if defined(__APPLE__)
    // The library calls kevent64 on Darwin and never imports kevent, so
    // a shared build has no kevent slot to rebind. The kevent shadow
    // still serves direct calls from the tests.
    {"kevent64", reinterpret_cast<void const*>(&::kevent64), sys::kevent},
#elif defined(__FreeBSD__)
    COROSIO_FAULT_CENSUS(kevent),
#endif
#if defined(__APPLE__)
    {"select", reinterpret_cast<void const*>(&::corosio_fault_select),
     sys::select},
    {"select$DARWIN_EXTSN",
     reinterpret_cast<void const*>(&::corosio_fault_select_extsn), sys::count_},
#endif
#if BOOST_COROSIO_HAVE_LIBURING
    COROSIO_FAULT_CENSUS(io_uring_queue_init_params),
    COROSIO_FAULT_CENSUS(io_uring_queue_exit),
    COROSIO_FAULT_CENSUS(io_uring_submit),
    COROSIO_FAULT_CENSUS(io_uring_submit_and_wait_timeout),
    COROSIO_FAULT_CENSUS(io_uring_submit_and_get_events),
    COROSIO_FAULT_CENSUS(io_uring_wait_cqe_timeout),
    COROSIO_FAULT_CENSUS(io_uring_peek_batch_cqe),
#endif
};

constexpr std::size_t census_count = sizeof(census) / sizeof(census[0]);

// What the readback below concluded, per census entry: whether a call
// the library makes actually lands in the shadow. Written once during
// static initialisation, read by hook_is_live.
bool census_live[census_count];

// Alias entries name a second spelling of a symbol the library may or
// may not have been built to call: the glibc fortify wrappers and the
// Darwin `$` suffixes.
[[maybe_unused]] bool
is_alias_entry(char const* name) noexcept
{
    return std::strncmp(name, "__", 2) == 0 || std::strchr(name, '$');
}

// The OpenSSL entry points, distinguished by their library prefix (no
// libc symbol begins with any of these). They live in the
// libboost_corosio_openssl satellite, not the main library.
[[maybe_unused]] bool
is_openssl_entry(char const* name) noexcept
{
    return std::strncmp(name, "BIO_", 4) == 0 ||
        std::strncmp(name, "SSL_", 4) == 0 ||
        std::strncmp(name, "X509_", 5) == 0;
}

#if defined(__APPLE__)

// One census symbol whose import slot in the dylib is to be rewritten.
// Mach-O's two-level namespace records libSystem as the source of the
// dylib's imports at link time, so a bound slot holds exactly
// libSystem's entry point for the symbol and can be recognised by its
// value alone. That reads the same in a classic lazy-pointer section
// and in the `__got` of a chained-fixups image, and needs neither the
// indirect symbol table nor the chained-fixup imports table, both of
// which vary with the linker that produced the dylib.
struct rebind_target
{
    char const* name;
    void const* hook;
    void const* real;
    unsigned rebound;
    unsigned unbound;
};

// Visit every section of `hdr` that can hold a bound import pointer:
// the classic lazy and non-lazy pointer sections, plus the `__got`
// family a chained-fixups image uses in their place.
template<class F>
void
for_each_import_section(
    mach_header_64 const* hdr, std::intptr_t slide, F&& f) noexcept
{
    auto const* cmd = reinterpret_cast<load_command const*>(hdr + 1);
    for (std::uint32_t i = 0; i < hdr->ncmds; ++i)
    {
        if (cmd->cmd == LC_SEGMENT_64)
        {
            auto const* seg = reinterpret_cast<segment_command_64 const*>(cmd);
            auto const* sec = reinterpret_cast<section_64 const*>(seg + 1);
            for (std::uint32_t j = 0; j < seg->nsects; ++j, ++sec)
            {
                std::uint32_t const type = sec->flags & SECTION_TYPE;
                if (type != S_NON_LAZY_SYMBOL_POINTERS &&
                    type != S_LAZY_SYMBOL_POINTERS &&
                    std::strncmp(sec->sectname, "__got", 16) != 0 &&
                    std::strncmp(sec->sectname, "__auth_got", 16) != 0)
                    continue;
                std::size_t const count =
                    static_cast<std::size_t>(sec->size) / sizeof(void*);
                if (count == 0)
                    continue;
                f(seg, sec,
                  reinterpret_cast<void**>(
                      static_cast<std::uintptr_t>(sec->addr) + slide),
                  count);
            }
        }
        cmd = reinterpret_cast<load_command const*>(
            reinterpret_cast<char const*>(cmd) + cmd->cmdsize);
    }
}

// Ask the kernel for `prot` over the pages covering the byte range.
// VM_PROT_COPY asks for a private copy of a file-backed mapping, which
// is what a plain write request is refused on.
bool
protect_pages(void* addr, std::size_t bytes, vm_prot_t prot) noexcept
{
    auto const page          = static_cast<vm_address_t>(::getpagesize());
    auto const start         = reinterpret_cast<vm_address_t>(addr);
    vm_address_t const begin = start & ~(page - 1);
    vm_size_t const len = ((start + bytes + page - 1) & ~(page - 1)) - begin;
    if (::vm_protect(mach_task_self(), begin, len, FALSE, prot) == KERN_SUCCESS)
        return true;
    return ::vm_protect(
               mach_task_self(), begin, len, FALSE, prot | VM_PROT_COPY) ==
        KERN_SUCCESS;
}

// True for a segment dyld maps read-only again once it has applied its
// fixups, which is the one that has to be reprotected after the write.
bool
is_const_segment(segment_command_64 const* seg) noexcept
{
    char name[17] = {};
    std::memcpy(name, seg->segname, 16);
    return std::strstr(name, "_CONST") != nullptr;
}

// Point every matching import slot at the shadow. Reports through
// `ok`, and leaves the counting to the verification pass so that what
// is checked is the memory as it stands afterwards, not what this
// pass believes it wrote.
void
rebind_imports(
    mach_header_64 const* hdr,
    std::intptr_t slide,
    rebind_target const* targets,
    std::size_t n,
    bool& ok) noexcept
{
    for_each_import_section(
        hdr, slide,
        [&](segment_command_64 const* seg, section_64 const* sec, void** slots,
            std::size_t count) {
            std::size_t hits = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                for (std::size_t k = 0; k < n; ++k)
                {
                    if (slots[i] == targets[k].real)
                        ++hits;
                }
            }
            if (hits == 0)
                return;
            if (!protect_pages(
                    slots, count * sizeof(void*), VM_PROT_READ | VM_PROT_WRITE))
            {
                std::fprintf(
                    stderr,
                    "fault harness: %.16s,%.16s refused to become writable\n",
                    seg->segname, sec->sectname);
                ok = false;
                return;
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                for (std::size_t k = 0; k < n; ++k)
                {
                    if (slots[i] != targets[k].real)
                        continue;
                    slots[i] = const_cast<void*>(targets[k].hook);
                    break;
                }
            }
            if (is_const_segment(seg))
                std::ignore =
                    protect_pages(slots, count * sizeof(void*), VM_PROT_READ);
        });
}

// Count, per symbol, the slots that now hold the shadow and the slots
// that still hold libSystem's entry point. `scanned` carries the size
// of the search, which is what separates a rewrite that missed a
// symbol from a Mach-O layout this walk does not recognise at all.
void
tally_imports(
    mach_header_64 const* hdr,
    std::intptr_t slide,
    rebind_target* targets,
    std::size_t n,
    std::size_t& sections,
    std::size_t& scanned) noexcept
{
    for_each_import_section(
        hdr, slide,
        [&](segment_command_64 const*, section_64 const*, void** slots,
            std::size_t count) {
            ++sections;
            scanned += count;
            for (std::size_t i = 0; i < count; ++i)
            {
                for (std::size_t k = 0; k < n; ++k)
                {
                    if (slots[i] == targets[k].hook)
                        ++targets[k].rebound;
                    else if (slots[i] == targets[k].real)
                        ++targets[k].unbound;
                }
            }
        });
}

// Rewrite the loaded corosio dylib's import slots so that library code
// reaches the shadows. dyld applies `__DATA,__interpose` only from
// dylibs, never from the main executable, and the two-level namespace
// leaves an executable-defined shadow out of the search entirely, so
// this is the only interposition available to a test binary.
void
interpose_corosio_dylib() noexcept
{
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
    // An arm64e slot holds a signed pointer; a plain store would
    // install a value the caller's authenticated branch rejects.
    die("fault harness: pointer-authenticated import slots cannot be "
        "rebound by a plain store");
#endif
#endif
    int const image = corosio_image_index();
    if (image < 0)
        die("fault harness: the corosio dylib left dyld's image list");
    auto const* hdr = reinterpret_cast<mach_header_64 const*>(
        ::_dyld_get_image_header(static_cast<std::uint32_t>(image)));
    if (!hdr || hdr->magic != MH_MAGIC_64)
        die("fault harness: the corosio dylib is not a 64-bit Mach-O image");
    auto const slide =
        ::_dyld_get_image_vmaddr_slide(static_cast<std::uint32_t>(image));

    rebind_target targets[sizeof(census) / sizeof(census[0])] = {};
    std::size_t n                                             = 0;
    for (auto const& e : census)
    {
        // An alias is a second spelling the library is not known to
        // bind; libSystem may even give both spellings one entry
        // point, which a value match cannot tell apart. OpenSSL names
        // belong to the satellite dylib, handled by its own pass.
        if (is_alias_entry(e.name) || is_openssl_entry(e.name))
            continue;
        void* real = ::dlsym(RTLD_NEXT, e.name);
        if (!real)
        {
            char msg[160];
            std::snprintf(
                msg, sizeof(msg),
                "fault harness: %s has no implementation behind the shadow",
                e.name);
            die(msg);
        }
        for (std::size_t k = 0; k < n; ++k)
        {
            if (targets[k].real != real)
                continue;
            char msg[192];
            std::snprintf(
                msg, sizeof(msg),
                "fault harness: %s and %s share one libSystem entry point",
                targets[k].name, e.name);
            die(msg);
        }
        targets[n].name = e.name;
        targets[n].hook = e.hook;
        targets[n].real = real;
        ++n;
    }

    bool ok = true;
    rebind_imports(hdr, slide, targets, n, ok);
    std::size_t sections = 0, scanned = 0;
    tally_imports(hdr, slide, targets, n, sections, scanned);
    for (std::size_t k = 0; k < n; ++k)
    {
        auto const& t = targets[k];
        if (t.unbound != 0)
        {
            std::fprintf(
                stderr,
                "fault harness: %s still reaches libSystem "
                "through %u of the dylib's import slots\n",
                t.name, t.unbound);
            ok = false;
        }
        // A census name with no slot at all is as much a defect as one
        // that refused to move: every arm on it would sit dead.
        if (t.rebound == 0)
        {
            std::fprintf(
                stderr, "fault harness: %s is not among the dylib's imports\n",
                t.name);
            ok = false;
        }
    }
    if (!ok)
    {
        std::fprintf(
            stderr,
            "fault harness: %zu import sections, %zu slots "
            "scanned in %s\n",
            sections, scanned,
            ::_dyld_get_image_name(static_cast<std::uint32_t>(image)));
        die("fault harness: the corosio dylib's imports were not rebound");
    }
}

// Interpose the OpenSSL entry points in the satellite dylib. Fail-soft
// by design: an entry that cannot be resolved or rebound is simply left
// not live (its census_live stays false, so the TLS fault suite skips
// it), never fatal. This keeps a build where the engine is absent, or a
// linker layout the rebinder cannot reach, from breaking every other
// fault suite in the binary. `census_live` for the OpenSSL entries is
// set here.
void
interpose_openssl_dylib() noexcept
{
    int const image = corosio_openssl_image_index();
    if (image < 0)
        return;
    auto const* hdr = reinterpret_cast<mach_header_64 const*>(
        ::_dyld_get_image_header(static_cast<std::uint32_t>(image)));
    if (!hdr || hdr->magic != MH_MAGIC_64)
        return;
    auto const slide =
        ::_dyld_get_image_vmaddr_slide(static_cast<std::uint32_t>(image));

    rebind_target targets[sizeof(census) / sizeof(census[0])] = {};
    std::size_t census_of[sizeof(census) / sizeof(census[0])] = {};
    std::size_t n                                             = 0;
    for (std::size_t i = 0; i < census_count; ++i)
    {
        auto const& e = census[i];
        if (!is_openssl_entry(e.name))
            continue;
        // Resolve the real function the same way the shadow will; if it
        // cannot be found here it would only die when first called, so
        // skip it and leave the entry not live.
        void* real = ::dlsym(RTLD_NEXT, e.name);
        if (!real)
            continue;
        targets[n].name = e.name;
        targets[n].hook = e.hook;
        targets[n].real = real;
        census_of[n]    = i;
        ++n;
    }
    if (n == 0)
        return;

    bool ok = true;
    rebind_imports(hdr, slide, targets, n, ok);
    std::size_t sections = 0, scanned = 0;
    tally_imports(hdr, slide, targets, n, sections, scanned);
    for (std::size_t k = 0; k < n; ++k)
    {
        // Live only if every slot for the symbol moved to the hook.
        bool const bound = targets[k].rebound != 0 && targets[k].unbound == 0;
        census_live[census_of[k]] = bound;
        if (!bound)
            std::fprintf(
                stderr,
                "fault harness: OpenSSL %s not interposed in the satellite "
                "dylib (rebound %u, still real %u)\n",
                targets[k].name, targets[k].rebound, targets[k].unbound);
    }
}
#endif

// A shared build only reaches the shadows through the dynamic loader,
// and a loader that resolved the library's calls elsewhere would leave
// every fault silently dead. Prove the binding instead of assuming it:
// on ELF the library binds through the executable's dynamic symbol
// table, which -Bsymbolic or -fno-plt would bypass; on Mach-O the
// binding has to be installed here first.
int const readback = [] {
    // A static build resolved the calls at link time, so every shadow
    // this platform has is reached by construction.
    for (auto& live : census_live)
        live = true;
    if (!corosio_is_shared())
        return 0;
#if defined(__APPLE__)
    interpose_corosio_dylib();
    // It dies unless every non-alias, non-OpenSSL name was rebound, so
    // surviving it settles those; the aliases it skipped bind nothing.
    for (std::size_t i = 0; i < census_count; ++i)
        census_live[i] = !is_alias_entry(census[i].name) &&
            !is_openssl_entry(census[i].name);
    // The OpenSSL satellite is optional and its rebinding is best-effort;
    // this sets census_live for the entries it interposes.
    interpose_openssl_dylib();
#else
    bool ok = true;
    for (std::size_t i = 0; i < census_count; ++i)
    {
        auto const& e  = census[i];
        void* bound    = ::dlsym(RTLD_DEFAULT, e.name);
        census_live[i] = (bound == e.hook);
        if (bound == e.hook)
            continue;
        // A null binding means this libc does not expose the name as a
        // dynamic symbol at all: an old-glibc inline like `fstat` that
        // redirects to `__fxstat`, so the library never reaches it
        // through a PLT slot and the shadow is simply inapplicable. An
        // alias is likewise a name the library was not built to call.
        // Neither is a broken interposition, so leave the entry not live.
        if (bound == nullptr || is_alias_entry(e.name))
            continue;
        // A non-null binding to something other than our hook is the real
        // failure: the call resolved to the actual libc function,
        // bypassing the shadow (-Bsymbolic, -fno-plt).
        std::fprintf(
            stderr, "fault harness: %s is bound to %p, hook is %p\n", e.name,
            bound, e.hook);
        ok = false;
    }
    if (!ok)
        die("fault harness: shadows are not interposing libboost_corosio.so");
#endif
    return 0;
}();

} // namespace

bool
hook_is_live(sys which) noexcept
{
    // Not a symbol: the replacement allocation functions always link.
    if (which == sys::cpp_new)
        return true;
    // Not a symbol: it works by clamping the ring liburing's own
    // shadows drive, so it lives exactly when they do.
    if (which == sys::uring_sqe_full || which == sys::uring_sq_fill)
        which = sys::io_uring_submit;
    // Not a symbol either: it is a slice of the kevent shadow.
    if (which == sys::kevent_register || which == sys::kevent_wait)
        which = sys::kevent;
    for (std::size_t i = 0; i < census_count; ++i)
    {
        if (census[i].id == which && census_live[i])
            return true;
    }
    return false;
}

} // namespace boost::corosio::test::fault
