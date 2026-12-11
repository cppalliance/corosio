//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Demo 4: PMR Allocator Propagation, Telemetry, and Fast-Path Comparison
//
// Part 4a: Propagate a stack-buffered std::pmr::polymorphic_allocator via
//          exec::get_frame_allocator / stdexec::get_allocator into capy::task
//          and back out through await_sender's bridge_env into exec::function
//          (zero global ::operator new, sizeof(capy::task<results<size_t>>) ==
//          sizeof(void*), clean unwind), plus foreign-scheduler portability.
// Part 4b: Empirical sizeof(...) and scoped ::operator new audit across
//          io_scheduler::schedule(), async_read_some, multi-step pipelines,
//          exec::any_sender, exec::function (default & PMR get_frame_allocator),
//          foreign-scheduler fallback, and capy::task.
// Part 4c: Pre-filled loopback socket fast-path benchmark comparing capy::task,
//          pure stdexec::repeat_until + async_read_some, and exec::function
//          with exec::get_frame_allocator backed by recycling_memory_resource.

#include "corosio_exec.hpp"

#include <boost/corosio/test/socket_pair.hpp>
#include <boost/capy/ex/recycling_memory_resource.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <exec/any_sender_of.hpp>
#include <exec/function.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory_resource>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <malloc.h>
#endif

/*
    Demo 4 overview:
    - Global operator new / operator delete hooks count allocations only when
      g_track_depth > 0 inside a scoped_new_audit window, separating one-time
      socket and context setup from steady-state operation costs.
    - Stack-backed PMR memory_resource instances and tracking_memory_resource
      must outlive every coroutine frame allocated from them; defer_awaitable
      destroys aw_ (unwinding any coroutine frames) before destroying the
      deferred factory or returning control to the caller.
    - Pre-filled loopback socket benchmarks use captureless parameter-passing
      coroutines and count actual read_some completions in both loops.
*/

namespace {

std::atomic<int> g_track_depth{0};
std::atomic<std::size_t> g_new_calls{0};
std::atomic<std::size_t> g_new_bytes{0};

void* alloc_unaligned(std::size_t sz)
{
    if(g_track_depth.load(std::memory_order_relaxed) > 0)
    {
        g_new_calls.fetch_add(1, std::memory_order_relaxed);
        g_new_bytes.fetch_add(sz, std::memory_order_relaxed);
    }
    void* p = std::malloc(sz ? sz : 1);
    if(!p)
        throw std::bad_alloc();
    return p;
}

void* alloc_aligned(std::size_t sz, std::size_t align)
{
    if(g_track_depth.load(std::memory_order_relaxed) > 0)
    {
        g_new_calls.fetch_add(1, std::memory_order_relaxed);
        g_new_bytes.fetch_add(sz, std::memory_order_relaxed);
    }
    std::size_t req = sz ? sz : 1;
#ifdef _WIN32
    void* p = _aligned_malloc(req, align);
#else
    if(align < sizeof(void*))
        align = sizeof(void*);
    std::size_t rounded = ((req + align - 1) / align) * align;
    void* p = std::aligned_alloc(align, rounded);
#endif
    if(!p)
        throw std::bad_alloc();
    return p;
}

struct scoped_new_audit
{
    std::size_t start_calls;
    std::size_t start_bytes;

    scoped_new_audit() noexcept
    {
        g_track_depth.fetch_add(1, std::memory_order_acq_rel);
        start_calls = g_new_calls.load(std::memory_order_acquire);
        start_bytes = g_new_bytes.load(std::memory_order_acquire);
    }

    ~scoped_new_audit()
    {
        g_track_depth.fetch_sub(1, std::memory_order_acq_rel);
    }

    scoped_new_audit(scoped_new_audit const&) = delete;
    scoped_new_audit& operator=(scoped_new_audit const&) = delete;

    std::size_t calls() const noexcept
    {
        return g_new_calls.load(std::memory_order_acquire) - start_calls;
    }

    std::size_t bytes() const noexcept
    {
        return g_new_bytes.load(std::memory_order_acquire) - start_bytes;
    }
};

} // namespace

void* operator new(std::size_t sz)
{
    return alloc_unaligned(sz);
}

void* operator new[](std::size_t sz)
{
    return alloc_unaligned(sz);
}

void* operator new(std::size_t sz, std::nothrow_t const&) noexcept
{
    try
    {
        return alloc_unaligned(sz);
    }
    catch(...)
    {
        return nullptr;
    }
}

void* operator new[](std::size_t sz, std::nothrow_t const&) noexcept
{
    try
    {
        return alloc_unaligned(sz);
    }
    catch(...)
    {
        return nullptr;
    }
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

void operator delete[](void* p) noexcept
{
    std::free(p);
}

void operator delete[](void* p, std::size_t) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::nothrow_t const&) noexcept
{
    std::free(p);
}

void operator delete[](void* p, std::nothrow_t const&) noexcept
{
    std::free(p);
}

void* operator new(std::size_t sz, std::align_val_t al)
{
    return alloc_aligned(sz, static_cast<std::size_t>(al));
}

void* operator new[](std::size_t sz, std::align_val_t al)
{
    return alloc_aligned(sz, static_cast<std::size_t>(al));
}

void* operator new(
    std::size_t sz, std::align_val_t al, std::nothrow_t const&) noexcept
{
    try
    {
        return alloc_aligned(sz, static_cast<std::size_t>(al));
    }
    catch(...)
    {
        return nullptr;
    }
}

void* operator new[](
    std::size_t sz, std::align_val_t al, std::nothrow_t const&) noexcept
{
    try
    {
        return alloc_aligned(sz, static_cast<std::size_t>(al));
    }
    catch(...)
    {
        return nullptr;
    }
}

void operator delete(void* p, std::align_val_t) noexcept
{
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}

void operator delete(void* p, std::size_t, std::align_val_t) noexcept
{
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}

void operator delete[](void* p, std::align_val_t) noexcept
{
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}

void operator delete[](void* p, std::size_t, std::align_val_t) noexcept
{
#ifdef _WIN32
    _aligned_free(p);
#else
    std::free(p);
#endif
}

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;

namespace {

static_assert(
    sizeof(capy::task<capy::results<std::size_t>>) == sizeof(void*),
    "capy::task must remain pointer-sized");

// ---------------------------------------------------------------------------
// Part 4a: PMR get_allocator propagation & foreign-scheduler portability
// ---------------------------------------------------------------------------

capy::task<capy::results<std::size_t>>
inner_socket_read(corosio::tcp_socket& sock, capy::mutable_buffer buf)
{
    auto r = co_await sock.read_some(buf);
    co_return r;
}

capy::task<std::error_code>
outer_socket_read(
    corosio::tcp_socket& sock,
    char* dst,
    std::size_t expected_bytes,
    std::size_t& out_n)
{
    out_n = 0;
    while(out_n < expected_bytes)
    {
        auto [ec, n] = co_await inner_socket_read(
            sock,
            capy::mutable_buffer(dst + out_n, expected_bytes - out_n));
        out_n += n;
        if(ec)
            co_return ec;
    }
    co_return std::error_code{};
}

void test_pmr_propagation_and_foreign_scheduler()
{
    // 4a-1: Stack-buffered PMR arena propagated via stdexec::get_allocator
    {
        corosio::io_context ioc;
        auto [sp_ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!sp_ec);

        std::array<std::byte, 8192> stack_arena{};
        std::pmr::monotonic_buffer_resource mono(
            stack_arena.data(),
            stack_arena.size(),
            std::pmr::null_memory_resource());
        corosio_exec::tracking_memory_resource tracker(&mono);
        std::pmr::polymorphic_allocator<std::byte> alloc(&tracker);

        char rx_buf[64]{};
        std::size_t rx_n = 0;
        std::size_t writer_new_calls = 0;

        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& cli) -> capy::task<> {
                std::string_view msg = "pmr-stack-arena";
                auto [wec, wn] = co_await capy::write(
                    cli, capy::const_buffer(msg.data(), msg.size()));
                corosio_exec::check(!wec && wn == msg.size());
            }(cli_sock));

        std::size_t pipe_new_calls = 0;
        {
            scoped_new_audit audit;
            auto out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    corosio_exec::defer_awaitable([&]() {
                        return outer_socket_read(
                            srv_sock, rx_buf, 15, rx_n);
                    }),
                    ex::prop{ex::get_allocator, alloc}));
            pipe_new_calls = audit.calls();
            corosio_exec::check(out.succeeded && !out.has_error());
        }
        std::ignore = writer_new_calls;

        // First capy::run_async on fresh ioc may warm recycling allocator if needed;
        // outer_socket_read + inner_socket_read came strictly from stack_arena!
        corosio_exec::check(rx_n == 15);
        corosio_exec::check(std::string_view(rx_buf, rx_n) == "pmr-stack-arena");
        corosio_exec::check(tracker.allocs.load() >= 1);
        corosio_exec::check(tracker.live_blocks.load() == 0);
        corosio_exec::check(tracker.allocs.load() == tracker.deallocs.load());
        // Verify zero global heap allocations inside the stack-arena PMR window.
        corosio_exec::check(pipe_new_calls == 0);
    }

    // 4a-2: Abrupt ~io_context() teardown under stack-buffered PMR allocator
    {
        std::array<std::byte, 8192> stack_arena{};
        std::pmr::monotonic_buffer_resource mono(
            stack_arena.data(),
            stack_arena.size(),
            std::pmr::null_memory_resource());
        corosio_exec::tracking_memory_resource tracker(&mono);
        std::pmr::polymorphic_allocator<std::byte> alloc(&tracker);

        corosio::io_context remote_ioc;
        corosio::tcp_acceptor acc(
            remote_ioc,
            corosio::endpoint(corosio::ipv4_address::loopback(), 0));
        auto ep = acc.local_endpoint();
        corosio::tcp_socket remote_peer(remote_ioc);
        bool accepted = false;
        bool accept_failed = false;
        capy::run_async(remote_ioc.get_executor())(
            [](corosio::tcp_acceptor& a,
               corosio::tcp_socket& s,
               bool& ok,
               bool& failed) -> capy::task<> {
                auto [ec] = co_await a.accept(s);
                if(ec)
                    failed = true;
                else
                    ok = true;
            }(acc, remote_peer, accepted, accept_failed));

        std::optional<corosio::io_context> client_ioc;
        client_ioc.emplace();

        bool connected = false;
        auto leaf_coro = [&]() -> capy::task<void> {
            corosio::tcp_socket sock(*client_ioc);
            auto [cec] = co_await sock.connect(ep);
            corosio_exec::check(!cec);
            connected = true;
            char c;
            std::ignore = co_await sock.read_some(capy::mutable_buffer(&c, 1));
        };

        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::write_env(
                corosio_exec::defer_awaitable(leaf_coro),
                ex::prop{ex::get_allocator, alloc}),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{*client_ioc}, &out));
        ex::start(op);

        for(int spin = 0;; ++spin)
        {
            if(connected && accepted)
                break;
            corosio_exec::check(spin < 200000);
            corosio_exec::check(!accept_failed);
            corosio_exec::check(!out.has_error() && !out.stopped);
            std::ignore = remote_ioc.poll();
            std::ignore = client_ioc->poll();
        }
        corosio_exec::check(tracker.live_blocks.load() >= 1);

        client_ioc.reset();

        corosio_exec::check(out.stopped);
        corosio_exec::check(tracker.live_blocks.load() == 0);
        corosio_exec::check(tracker.allocs.load() == tracker.deallocs.load());

        remote_peer.close();
        acc.close();
        remote_ioc.restart();
        remote_ioc.run();
    }

    // 4a-3: Generic socket sender driven by foreign scheduler (stdexec::sync_wait)
    {
        corosio::io_context ioc;
        auto [sp_ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!sp_ec);

        auto wg = capy::make_work_guard(ioc.get_executor());
        std::thread io_thread([&] { ioc.run(); });

        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& cli) -> capy::task<> {
                std::string_view msg = "foreign-ok";
                auto [wec, wn] = co_await capy::write(
                    cli, capy::const_buffer(msg.data(), msg.size()));
                corosio_exec::check(!wec && wn == msg.size());
            }(cli_sock));

        char buf[32]{};
        std::size_t nread = 0;
        auto res = ex::sync_wait(
            corosio_exec::async_read_some(
                srv_sock, capy::mutable_buffer(buf, sizeof(buf)), &nread));

        wg.reset();
        io_thread.join();

        corosio_exec::check(res.has_value());
        corosio_exec::check(nread > 0 && nread <= 10);
        corosio_exec::check(
            std::string_view(buf, nread) ==
            std::string_view("foreign-ok").substr(0, nread));
    }

    // 4a-4: exec::get_frame_allocator precedence + bidirectional bridge_env
    {
        corosio::io_context ioc;
        auto [sp_ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!sp_ec);

        std::array<std::byte, 8192> frame_arena{};
        std::pmr::monotonic_buffer_resource mono_frame(
            frame_arena.data(),
            frame_arena.size(),
            std::pmr::null_memory_resource());
        corosio_exec::tracking_memory_resource tracker_frame(&mono_frame);
        std::pmr::polymorphic_allocator<std::byte> frame_alloc(&tracker_frame);

        std::array<std::byte, 4096> other_arena{};
        std::pmr::monotonic_buffer_resource mono_other(
            other_arena.data(),
            other_arena.size(),
            std::pmr::null_memory_resource());
        corosio_exec::tracking_memory_resource tracker_other(&mono_other);
        std::pmr::polymorphic_allocator<std::byte> other_alloc(&tracker_other);

        // Warm process-wide recycling allocator outside scoped_new_audit.
        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& cli) -> capy::task<> {
                std::string_view msg = "frame-alloc-ok!";
                auto [wec, wn] = co_await capy::write(
                    cli, capy::const_buffer(msg.data(), msg.size()));
                corosio_exec::check(!wec && wn == msg.size());
            }(cli_sock));
        ioc.run();
        ioc.restart();

        char rx_buf[64]{};
        std::size_t rx_n = 0;
        std::size_t pipe_new_calls = 0;
        {
            scoped_new_audit audit;
            auto out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    corosio_exec::defer_awaitable([&]() {
                        return outer_socket_read(
                            srv_sock, rx_buf, 15, rx_n);
                    }),
                    ex::env{
                        ex::prop{exec::get_frame_allocator, frame_alloc},
                        ex::prop{ex::get_allocator, other_alloc}}));
            pipe_new_calls = audit.calls();
            corosio_exec::check(out.succeeded && !out.has_error());
        }

        corosio_exec::check(rx_n == 15);
        corosio_exec::check(
            std::string_view(rx_buf, rx_n) == "frame-alloc-ok!");
        corosio_exec::check(pipe_new_calls == 0);
        corosio_exec::check(tracker_frame.allocs.load() >= 1);
        corosio_exec::check(tracker_frame.live_blocks.load() == 0);
        corosio_exec::check(
            tracker_frame.allocs.load() == tracker_frame.deallocs.load());
        corosio_exec::check(tracker_other.allocs.load() == 0);
        ioc.restart();

        // Bidirectional coroutine -> await_sender -> exec::function using the
        // same stack PMR arena propagated via bridge_env::query(get_frame_allocator).
        // Note: stdexec 307b83c5 requires listing get_frame_allocator_t in
        // exec::queries<...> for exec::function to forward it (automated in
        // P4223R2 R2 / stdexec 8a255777).
        using fn_sigs_t = ex::completion_signatures<
            ex::set_value_t(),
            ex::set_error_t(std::error_code),
            ex::set_error_t(std::exception_ptr),
            ex::set_stopped_t()>;
        using fn_queries_t = exec::queries<
            capy::executor_ref(corosio_exec::get_context_executor_t) noexcept,
            std::pmr::polymorphic_allocator<std::byte>(
                exec::get_frame_allocator_t) noexcept>;
        using fn_read_t = exec::function<
            ex::sender_tag(
                corosio::tcp_socket*,
                capy::mutable_buffer,
                std::size_t*),
            fn_sigs_t,
            fn_queries_t>;

        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& cli) -> capy::task<> {
                std::string_view msg = "bridge-fn";
                auto [wec, wn] = co_await capy::write(
                    cli, capy::const_buffer(msg.data(), msg.size()));
                corosio_exec::check(!wec && wn == msg.size());
            }(cli_sock));
        ioc.run();
        ioc.restart();

        char fn_buf[32]{};
        std::size_t fn_n = 0;
        std::size_t before_allocs = tracker_frame.allocs.load();
        std::size_t bridge_new_calls = 0;

        auto bridge_coro = [](
                               corosio::tcp_socket& sock,
                               char* buf,
                               std::size_t& total_n) -> capy::task<> {
            std::size_t chunk = 0;
            while(total_n < 9)
            {
                fn_read_t fn_read(
                    &sock,
                    capy::mutable_buffer(buf + total_n, 9 - total_n),
                    &chunk,
                    [](corosio::tcp_socket* s,
                       capy::mutable_buffer b,
                       std::size_t* out_n) {
                        return corosio_exec::async_read_some(*s, b, out_n);
                    });
                auto [rec] = co_await corosio_exec::await_sender(
                    std::move(fn_read));
                corosio_exec::check(!rec);
                total_n += chunk;
            }
        };

        {
            scoped_new_audit audit;
            auto out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    corosio_exec::defer_awaitable([&]() {
                        return bridge_coro(srv_sock, fn_buf, fn_n);
                    }),
                    ex::prop{exec::get_frame_allocator, frame_alloc}));
            bridge_new_calls = audit.calls();
            corosio_exec::check(out.succeeded && !out.has_error());
        }

        corosio_exec::check(fn_n == 9);
        corosio_exec::check(std::string_view(fn_buf, fn_n) == "bridge-fn");
        corosio_exec::check(bridge_new_calls == 0);
        corosio_exec::check(
            tracker_frame.allocs.load() - before_allocs >= 2);
        corosio_exec::check(tracker_frame.live_blocks.load() == 0);
        corosio_exec::check(
            tracker_frame.allocs.load() == tracker_frame.deallocs.load());
    }

    std::cout << "[Demo 4a] Stack-PMR get_frame_allocator + get_allocator (0 heap allocs) + foreign sync_wait verified\n";
}

// ---------------------------------------------------------------------------
// Part 4b: Empirical sizeof(...) and scoped ::operator new telemetry audit
// ---------------------------------------------------------------------------

void test_sizeof_and_allocation_audit()
{
    corosio::io_context ioc;
    corosio_exec::io_scheduler io_sched(ioc);

    // 1. io_scheduler::schedule()
    std::size_t sched_new_calls = 0;
    {
        corosio_exec::sender_outcome out;
        auto sndr = ex::schedule(io_sched);
        scoped_new_audit audit;
        auto op = ex::connect(
            std::move(sndr),
            corosio_exec::make_outcome_receiver(io_sched, &out));
        ex::start(op);
        ioc.run();
        sched_new_calls = audit.calls();
        corosio_exec::check(out.succeeded);
        corosio_exec::check(sched_new_calls == 0);
        using sched_op_t = decltype(op);
        std::cout << "[Demo 4b] Audit:\n"
                  << "  io_scheduler::schedule()      op=" << sizeof(sched_op_t)
                  << "B, new_calls=" << sched_new_calls << "\n";
    }
    ioc.restart();

    // 2. Zero-frame async_read_some / async_write_some over socket pair
    std::size_t raw_rw_new_calls = 0;
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        char tx[] = "audit-ping";
        char rx[32]{};
        std::size_t nw = 0;
        std::size_t nr = 0;
        corosio_exec::sender_outcome out_w;
        corosio_exec::sender_outcome out_r;

        scoped_new_audit audit;
        auto op_w = ex::connect(
            ex::starts_on(
                io_sched,
                corosio_exec::async_write_some(
                    cli_sock, capy::const_buffer(tx, sizeof(tx) - 1), &nw)),
            corosio_exec::make_outcome_receiver(
                io_sched, &out_w, [&]() noexcept {
                    if(out_w.has_error() || out_w.stopped)
                        srv_sock.close();
                }));
        auto op_r = ex::connect(
            ex::starts_on(
                io_sched,
                corosio_exec::async_read_some(
                    srv_sock, capy::mutable_buffer(rx, sizeof(rx)), &nr)),
            corosio_exec::make_outcome_receiver(
                io_sched, &out_r, [&]() noexcept {
                    if(out_r.has_error() || out_r.stopped)
                        cli_sock.close();
                }));
        ex::start(op_w);
        ex::start(op_r);
        ioc.run();
        raw_rw_new_calls = audit.calls();

        corosio_exec::check(out_w.succeeded && out_r.succeeded);
        corosio_exec::check(nw > 0 && nw <= 10);
        corosio_exec::check(nr > 0 && nr <= nw);
        corosio_exec::check(
            std::string_view(rx, nr) == std::string_view(tx, nw).substr(0, nr));
        corosio_exec::check(raw_rw_new_calls == 0);

        using read_op_t = decltype(op_r);
        std::cout << "  async_read_some (io_sched)    op=" << sizeof(read_op_t)
                  << "B, new_calls=" << raw_rw_new_calls << "\n";
    }
    ioc.restart();

    // 3. Multi-step pure-sender connect + write + repeat_until(read_some)
    std::size_t pipe_new_calls = 0;
    {
        corosio::tcp_acceptor acc(
            ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
        auto ep = acc.local_endpoint();
        corosio::tcp_socket srv_peer(ioc);
        corosio::tcp_socket cli_sock(ioc);

        std::string req = "GET / HTTP/1.0\r\n\r\n";
        std::string reply = "HTTP/1.0 200 OK\r\n\r\nok";
        std::array<char, 64> srv_rx{};
        std::array<char, 64> cli_rx{};
        std::size_t srv_nread = 0;
        std::size_t cli_nread = 0;
        std::string got;
        got.reserve(128);

        auto srv_sender =
            corosio_exec::async_accept(acc, srv_peer)
            | ex::let_value([&]() {
                return corosio_exec::async_read_some(
                    srv_peer,
                    capy::mutable_buffer(srv_rx.data(), srv_rx.size()),
                    &srv_nread);
            })
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    srv_peer, capy::const_buffer(reply.data(), reply.size()));
            })
            | ex::then([&]() noexcept { srv_peer.close(); });

        auto cli_sender =
            corosio_exec::async_connect(cli_sock, ep)
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    cli_sock, capy::const_buffer(req.data(), req.size()));
            })
            | ex::let_value([&]() {
                return exec::repeat_until(
                    ex::let_value(ex::just(), [&]() {
                        return corosio_exec::async_read_some(
                            cli_sock,
                            capy::mutable_buffer(cli_rx.data(), cli_rx.size()),
                            &cli_nread);
                    })
                    | ex::then([&]() noexcept {
                        got.append(cli_rx.data(), cli_nread);
                        cli_nread = 0;
                        return false;
                    })
                    | ex::upon_error([&](auto&&) noexcept {
                        if(cli_nread > 0)
                        {
                            got.append(cli_rx.data(), cli_nread);
                            cli_nread = 0;
                        }
                        return true;
                    }));
            });

        corosio_exec::sender_outcome s_out, c_out;
        scoped_new_audit audit;
        auto op_s = ex::connect(
            ex::starts_on(io_sched, std::move(srv_sender)),
            corosio_exec::make_outcome_receiver(
                io_sched, &s_out, [&]() noexcept {
                    if(s_out.has_error() || s_out.stopped)
                        cli_sock.close();
                }));
        auto op_c = ex::connect(
            ex::starts_on(io_sched, std::move(cli_sender)),
            corosio_exec::make_outcome_receiver(
                io_sched, &c_out, [&]() noexcept {
                    if(c_out.has_error() || c_out.stopped)
                    {
                        acc.close();
                        srv_peer.close();
                    }
                }));
        ex::start(op_s);
        ex::start(op_c);
        ioc.run();
        pipe_new_calls = audit.calls();
        acc.close();

        corosio_exec::check(s_out.succeeded && c_out.succeeded);
        corosio_exec::check(got == reply);
        corosio_exec::check(pipe_new_calls == 0);

        using pipe_op_t = decltype(op_c);
        std::cout << "  multi-step connect+rw pipe    op=" << sizeof(pipe_op_t)
                  << "B, new_calls=" << pipe_new_calls << "\n";
    }
    ioc.restart();

    // 4. exec::any_sender over async_read_some
    std::size_t any_new_calls = 0;
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        using any_rcvr_t = exec::any_receiver<
            ex::completion_signatures<
                ex::set_value_t(),
                ex::set_error_t(std::error_code),
                ex::set_error_t(std::exception_ptr),
                ex::set_stopped_t()>,
            exec::queries<
                corosio_exec::io_scheduler(ex::get_start_scheduler_t) noexcept,
                corosio_exec::io_scheduler(ex::get_scheduler_t) noexcept>>;
        using any_sender_t = exec::any_sender<any_rcvr_t>;

        char msg[] = "erased";
        char rx[16]{};
        std::size_t nw = 0;
        std::size_t nr = 0;
        corosio_exec::sender_outcome out_w, out_r;

        scoped_new_audit audit;
        any_sender_t erased_read(
            corosio_exec::async_read_some(
                srv_sock, capy::mutable_buffer(rx, sizeof(rx)), &nr));
        auto op_w = ex::connect(
            ex::starts_on(
                io_sched,
                corosio_exec::async_write_some(
                    cli_sock, capy::const_buffer(msg, sizeof(msg) - 1), &nw)),
            corosio_exec::make_outcome_receiver(
                io_sched, &out_w, [&]() noexcept {
                    if(out_w.has_error() || out_w.stopped)
                        srv_sock.close();
                }));
        auto op_r = ex::connect(
            ex::starts_on(io_sched, std::move(erased_read)),
            corosio_exec::make_outcome_receiver(
                io_sched, &out_r, [&]() noexcept {
                    if(out_r.has_error() || out_r.stopped)
                        cli_sock.close();
                }));
        ex::start(op_w);
        ex::start(op_r);
        ioc.run();
        any_new_calls = audit.calls();

        corosio_exec::check(out_w.succeeded && out_r.succeeded);
        corosio_exec::check(nw > 0 && nw <= 6);
        corosio_exec::check(nr > 0 && nr <= nw);
        corosio_exec::check(
            std::string_view(rx, nr) == std::string_view(msg, nw).substr(0, nr));
        corosio_exec::check(any_new_calls >= 1);

        using any_op_t = decltype(op_r);
        std::cout << "  exec::any_sender read_some    op=" << sizeof(any_op_t)
                  << "B, new_calls=" << any_new_calls << "\n";
    }
    ioc.restart();

    // 4b. exec::function over async_read_some (default std::allocator)
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        using fn_sigs_t = ex::completion_signatures<
            ex::set_value_t(),
            ex::set_error_t(std::error_code),
            ex::set_error_t(std::exception_ptr),
            ex::set_stopped_t()>;
        using fn_queries_t = exec::queries<
            corosio_exec::io_scheduler(ex::get_start_scheduler_t) noexcept,
            corosio_exec::io_scheduler(ex::get_scheduler_t) noexcept>;
        using fn_sender_t = exec::function<
            ex::sender_tag(
                corosio::tcp_socket*,
                capy::mutable_buffer,
                std::size_t*),
            fn_sigs_t,
            fn_queries_t>;

        char msg[] = "fn-def";
        char rx[16]{};
        std::size_t nw = 0;
        std::size_t nr = 0;
        corosio_exec::sender_outcome out_w, out_r;

        std::size_t fn_ctor_new_calls = 0;
        std::size_t fn_total_new_calls = 0;
        {
            scoped_new_audit audit;
            fn_sender_t fn_read(
                &srv_sock,
                capy::mutable_buffer(rx, sizeof(rx)),
                &nr,
                [](corosio::tcp_socket* s,
                   capy::mutable_buffer b,
                   std::size_t* out_n) {
                    return corosio_exec::async_read_some(*s, b, out_n);
                });
            fn_ctor_new_calls = audit.calls();

            auto op_w = ex::connect(
                ex::starts_on(
                    io_sched,
                    corosio_exec::async_write_some(
                        cli_sock,
                        capy::const_buffer(msg, sizeof(msg) - 1),
                        &nw)),
                corosio_exec::make_outcome_receiver(
                    io_sched, &out_w, [&]() noexcept {
                        if(out_w.has_error() || out_w.stopped)
                            srv_sock.close();
                    }));
            auto op_r = ex::connect(
                ex::starts_on(io_sched, std::move(fn_read)),
                corosio_exec::make_outcome_receiver(
                    io_sched, &out_r, [&]() noexcept {
                        if(out_r.has_error() || out_r.stopped)
                            cli_sock.close();
                    }));
            ex::start(op_w);
            ex::start(op_r);
            ioc.run();
            fn_total_new_calls = audit.calls();

            using fn_op_t = decltype(op_r);
            corosio_exec::check(fn_ctor_new_calls == 0);
            corosio_exec::check(fn_total_new_calls == 1);
            std::cout << "  exec::function (default)      op=" << sizeof(fn_op_t)
                      << "B, ctor_new=" << fn_ctor_new_calls
                      << ", connect_new=" << fn_total_new_calls << "\n";
        }

        corosio_exec::check(out_w.succeeded && out_r.succeeded);
        corosio_exec::check(nw > 0 && nw <= 6);
        corosio_exec::check(nr > 0 && nr <= nw);
        corosio_exec::check(
            std::string_view(rx, nr) ==
            std::string_view(msg, nw).substr(0, nr));
    }
    ioc.restart();

    // 4c. exec::function over async_read_some (PMR exec::get_frame_allocator)
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        std::array<std::byte, 4096> stack_arena{};
        std::pmr::monotonic_buffer_resource mono(
            stack_arena.data(),
            stack_arena.size(),
            std::pmr::null_memory_resource());
        corosio_exec::tracking_memory_resource tracker(&mono);
        std::pmr::polymorphic_allocator<std::byte> frame_alloc(&tracker);

        using fn_sigs_t = ex::completion_signatures<
            ex::set_value_t(),
            ex::set_error_t(std::error_code),
            ex::set_error_t(std::exception_ptr),
            ex::set_stopped_t()>;
        using fn_queries_t = exec::queries<
            corosio_exec::io_scheduler(ex::get_start_scheduler_t) noexcept,
            corosio_exec::io_scheduler(ex::get_scheduler_t) noexcept,
            std::pmr::polymorphic_allocator<std::byte>(
                exec::get_frame_allocator_t) noexcept>;
        using fn_sender_t = exec::function<
            ex::sender_tag(
                corosio::tcp_socket*,
                capy::mutable_buffer,
                std::size_t*),
            fn_sigs_t,
            fn_queries_t>;

        char msg[] = "fn-pmr";
        char rx[16]{};
        std::size_t nw = 0;
        std::size_t nr = 0;
        corosio_exec::sender_outcome out_w, out_r;

        std::size_t fn_pmr_new_calls = 0;
        {
            scoped_new_audit audit;
            fn_sender_t fn_read(
                &srv_sock,
                capy::mutable_buffer(rx, sizeof(rx)),
                &nr,
                [](corosio::tcp_socket* s,
                   capy::mutable_buffer b,
                   std::size_t* out_n) {
                    return corosio_exec::async_read_some(*s, b, out_n);
                });

            auto op_w = ex::connect(
                ex::starts_on(
                    io_sched,
                    corosio_exec::async_write_some(
                        cli_sock,
                        capy::const_buffer(msg, sizeof(msg) - 1),
                        &nw)),
                corosio_exec::make_outcome_receiver(
                    io_sched, &out_w, [&]() noexcept {
                        if(out_w.has_error() || out_w.stopped)
                            srv_sock.close();
                    }));
            auto op_r = ex::connect(
                ex::starts_on(
                    io_sched,
                    ex::write_env(
                        std::move(fn_read),
                        ex::prop{exec::get_frame_allocator, frame_alloc})),
                corosio_exec::make_outcome_receiver(
                    io_sched, &out_r, [&]() noexcept {
                        if(out_r.has_error() || out_r.stopped)
                            cli_sock.close();
                    }));
            ex::start(op_w);
            ex::start(op_r);
            ioc.run();
            fn_pmr_new_calls = audit.calls();

            using fn_pmr_op_t = decltype(op_r);
            corosio_exec::check(fn_pmr_new_calls == 0);
            std::cout << "  exec::function (frame_alloc)  op="
                      << sizeof(fn_pmr_op_t)
                      << "B, new_calls=" << fn_pmr_new_calls
                      << ", pmr_allocs=" << tracker.allocs.load() << "\n";
        }

        corosio_exec::check(out_w.succeeded && out_r.succeeded);
        corosio_exec::check(nw > 0 && nw <= 6);
        corosio_exec::check(nr > 0 && nr <= nw);
        corosio_exec::check(
            std::string_view(rx, nr) ==
            std::string_view(msg, nw).substr(0, nr));
        corosio_exec::check(tracker.allocs.load() == 1);
        corosio_exec::check(tracker.deallocs.load() == 1);
        corosio_exec::check(tracker.live_blocks.load() == 0);
    }
    ioc.restart();

    // 5. Foreign-scheduler fallback (stdexec::sync_wait)
    std::size_t foreign_new_calls = 0;
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        // Warm writer before scoped_new_audit so only the foreign read is measured.
        char msg[] = "fallback";
        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& cli, char const* p) -> capy::task<> {
                auto [wec, wn] = co_await capy::write(
                    cli, capy::const_buffer(p, 8));
                corosio_exec::check(!wec && wn == 8);
            }(cli_sock, msg));

        auto wg = capy::make_work_guard(ioc.get_executor());
        std::thread io_thread([&] { ioc.run(); });

        char rx[16]{};
        std::size_t nr = 0;
        {
            scoped_new_audit audit;
            auto res = ex::sync_wait(
                corosio_exec::async_read_some(
                    srv_sock, capy::mutable_buffer(rx, sizeof(rx)), &nr));
            foreign_new_calls = audit.calls();
            corosio_exec::check(res.has_value());
        }

        wg.reset();
        io_thread.join();

        corosio_exec::check(nr > 0 && nr <= 8);
        corosio_exec::check(
            std::string_view(rx, nr) == std::string_view(msg, 8).substr(0, nr));
        corosio_exec::check(foreign_new_calls >= 1);
        std::cout << "  foreign sync_wait fallback    holder new_calls="
                  << foreign_new_calls << "\n";
    }
    ioc.restart();

    // 6. capy::task<capy::results<size_t>> handle size & warmed recycling steady-state
    {
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        auto warm_task = [](corosio::tcp_socket& w, corosio::tcp_socket& r) -> capy::task<> {
            char c = 'w';
            auto [wec, wn] = co_await capy::write(w, capy::const_buffer(&c, 1));
            corosio_exec::check(!wec && wn == 1);
            char b;
            auto [rec, rn] = co_await r.read_some(capy::mutable_buffer(&b, 1));
            corosio_exec::check(!rec && rn == 1 && b == 'w');
        };
        // Warm process-wide recycling_memory_resource once
        capy::run_async(ioc.get_executor())(warm_task(cli_sock, srv_sock));
        ioc.run();
        ioc.restart();

        std::size_t warmed_new_calls = 0;
        {
            scoped_new_audit audit;
            capy::run_async(ioc.get_executor())(warm_task(cli_sock, srv_sock));
            ioc.run();
            warmed_new_calls = audit.calls();
        }
        corosio_exec::check(warmed_new_calls == 0);
        std::cout << "  capy::task<results<size_t>>   handle="
                  << sizeof(capy::task<capy::results<std::size_t>>)
                  << "B, warmed new_calls=" << warmed_new_calls << "\n";
    }
}

// ---------------------------------------------------------------------------
// Part 4c: Pre-filled loopback socket fast-path benchmark
// ---------------------------------------------------------------------------

void test_prefilled_socket_fastpath_benchmark()
{
    constexpr std::size_t chunk_sz = 64;
    constexpr int chunks_per_batch = 32;
    constexpr int num_batches = 200; // 6,400 read_some ops per implementation
    constexpr std::size_t total_ops =
        static_cast<std::size_t>(chunks_per_batch) * num_batches;

    // Helper: pre-fill chunks_per_batch * chunk_sz bytes into writer, then drain
    // with reader inside one ioc.run() tick per batch so data is already in the
    // kernel socket buffer when each read_some starts.
    auto bench_capy_task = [&]() -> std::tuple<double, std::size_t, std::size_t> {
        corosio::io_context ioc;
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        std::array<char, chunk_sz * chunks_per_batch> tx{};
        tx.fill('K');
        std::array<char, chunk_sz> rx{};

        // Warm recycling allocator
        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& w,
               corosio::tcp_socket& r,
               std::array<char, chunk_sz * chunks_per_batch> const& tx_buf,
               std::array<char, chunk_sz>& rx_buf) -> capy::task<> {
                auto [wec, wn] = co_await capy::write(
                    w, capy::const_buffer(tx_buf.data(), rx_buf.size()));
                corosio_exec::check(!wec && wn == rx_buf.size());
                std::size_t got = 0;
                while(got < rx_buf.size())
                {
                    auto [rec, rn] = co_await r.read_some(
                        capy::mutable_buffer(
                            rx_buf.data() + got, rx_buf.size() - got));
                    corosio_exec::check(!rec && rn > 0);
                    got += rn;
                }
            }(cli_sock, srv_sock, tx, rx));
        ioc.run();
        ioc.restart();

        std::size_t total_read = 0;
        std::size_t capy_read_ops = 0;
        scoped_new_audit audit;
        auto t0 = std::chrono::steady_clock::now();

        for(int b = 0; b < num_batches; ++b)
        {
            capy::run_async(ioc.get_executor())(
                [](corosio::tcp_socket& w,
                   std::array<char, chunk_sz * chunks_per_batch> const& data)
                    -> capy::task<> {
                    auto [wec, wn] = co_await capy::write(
                        w, capy::const_buffer(data.data(), data.size()));
                    corosio_exec::check(!wec && wn == data.size());
                }(cli_sock, tx));
            ioc.run();
            ioc.restart();

            capy::run_async(ioc.get_executor())(
                [](corosio::tcp_socket& r,
                   std::array<char, chunk_sz>& buf,
                   std::size_t target_bytes,
                   std::size_t& out_read,
                   std::size_t& out_ops) -> capy::task<> {
                    std::size_t batch_read = 0;
                    while(batch_read < target_bytes)
                    {
                        auto rem = std::min(buf.size(), target_bytes - batch_read);
                        auto [rec, rn] = co_await r.read_some(
                            capy::mutable_buffer(buf.data(), rem));
                        corosio_exec::check(!rec && rn > 0);
                        ++out_ops;
                        batch_read += rn;
                    }
                    out_read += batch_read;
                }(srv_sock, rx, tx.size(), total_read, capy_read_ops));
            ioc.run();
            ioc.restart();
        }

        auto t1 = std::chrono::steady_clock::now();
        corosio_exec::check(total_read == total_ops * chunk_sz);
        corosio_exec::check(capy_read_ops >= total_ops);
        double ns_per_op =
            std::chrono::duration<double, std::nano>(t1 - t0).count() /
            static_cast<double>(capy_read_ops);
        return std::tuple{ns_per_op, audit.calls(), capy_read_ops};
    };

    auto bench_pure_stdexec = [&]() -> std::tuple<double, std::size_t, std::size_t> {
        corosio::io_context ioc;
        corosio_exec::io_scheduler sched(ioc);
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        std::array<char, chunk_sz * chunks_per_batch> tx{};
        tx.fill('S');
        std::array<char, chunk_sz> rx{};

        std::size_t total_read = 0;
        std::size_t stdexec_read_ops = 0;
        scoped_new_audit audit;
        auto t0 = std::chrono::steady_clock::now();

        for(int b = 0; b < num_batches; ++b)
        {
            auto w_out = corosio_exec::run_sender(
                ioc,
                corosio_exec::async_write(
                    cli_sock, capy::const_buffer(tx.data(), tx.size())));
            corosio_exec::check(w_out.succeeded);
            ioc.restart();

            std::size_t batch_read = 0;
            std::size_t nread = 0;
            auto r_sender = exec::repeat_until(
                ex::let_value(ex::just(), [&]() {
                    auto rem = std::min(chunk_sz, tx.size() - batch_read);
                    return corosio_exec::async_read_some(
                        srv_sock, capy::mutable_buffer(rx.data(), rem), &nread);
                })
                | ex::then([&]() noexcept {
                    corosio_exec::check(nread > 0);
                    ++stdexec_read_ops;
                    batch_read += nread;
                    nread = 0;
                    return batch_read >= tx.size();
                }));

            auto r_out = corosio_exec::run_sender(ioc, std::move(r_sender));
            corosio_exec::check(r_out.succeeded);
            total_read += batch_read;
            ioc.restart();
        }

        auto t1 = std::chrono::steady_clock::now();
        corosio_exec::check(total_read == total_ops * chunk_sz);
        corosio_exec::check(stdexec_read_ops >= total_ops);
        double ns_per_op =
            std::chrono::duration<double, std::nano>(t1 - t0).count() /
            static_cast<double>(stdexec_read_ops);
        return std::tuple{ns_per_op, audit.calls(), stdexec_read_ops};
    };

    auto bench_exec_function_batch = [&]() -> std::tuple<double, std::size_t, std::size_t> {
        corosio::io_context ioc;
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        std::array<char, chunk_sz * chunks_per_batch> tx{};
        tx.fill('B');
        std::array<char, chunk_sz> rx{};

        using fn_sigs_t = ex::completion_signatures<
            ex::set_value_t(),
            ex::set_error_t(std::error_code),
            ex::set_error_t(std::exception_ptr),
            ex::set_stopped_t()>;
        using fn_queries_t = exec::queries<
            corosio_exec::io_scheduler(ex::get_start_scheduler_t) noexcept,
            corosio_exec::io_scheduler(ex::get_scheduler_t) noexcept,
            std::pmr::polymorphic_allocator<std::byte>(
                exec::get_frame_allocator_t) noexcept>;

        struct batch_state
        {
            corosio::tcp_socket* sock;
            char* rx_buf;
            std::size_t chunk_cap;
            std::size_t target_bytes;
            std::size_t batch_read = 0;
            std::size_t nread = 0;
            std::size_t* total_ops = nullptr;
        };

        using fn_batch_t = exec::function<
            ex::sender_tag(batch_state*),
            fn_sigs_t,
            fn_queries_t>;

        std::pmr::polymorphic_allocator<std::byte> frame_alloc(
            capy::get_recycling_memory_resource());

        auto make_fn_batch = [&](batch_state* st) {
            return fn_batch_t(
                std::move(st),
                [](batch_state* s) {
                    return exec::repeat_until(
                        ex::let_value(ex::just(), [s]() {
                            auto rem = std::min(
                                s->chunk_cap, s->target_bytes - s->batch_read);
                            return corosio_exec::async_read_some(
                                *s->sock,
                                capy::mutable_buffer(s->rx_buf, rem),
                                &s->nread);
                        })
                        | ex::then([s]() noexcept {
                            corosio_exec::check(s->nread > 0);
                            ++(*s->total_ops);
                            s->batch_read += s->nread;
                            s->nread = 0;
                            return s->batch_read >= s->target_bytes;
                        }));
                });
        };

        // Warm recycling allocator for fn_batch frame size
        {
            auto w_out = corosio_exec::run_sender(
                ioc,
                corosio_exec::async_write(
                    cli_sock, capy::const_buffer(tx.data(), chunk_sz)));
            corosio_exec::check(w_out.succeeded);
            ioc.restart();

            std::size_t warm_ops = 0;
            batch_state st{&srv_sock, rx.data(), chunk_sz, chunk_sz, 0, 0, &warm_ops};
            auto r_out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    make_fn_batch(&st),
                    ex::prop{exec::get_frame_allocator, frame_alloc}));
            corosio_exec::check(r_out.succeeded && st.batch_read == chunk_sz);
            ioc.restart();
        }

        std::size_t total_read = 0;
        std::size_t fn_batch_ops = 0;
        scoped_new_audit audit;
        auto t0 = std::chrono::steady_clock::now();

        for(int b = 0; b < num_batches; ++b)
        {
            auto w_out = corosio_exec::run_sender(
                ioc,
                corosio_exec::async_write(
                    cli_sock, capy::const_buffer(tx.data(), tx.size())));
            corosio_exec::check(w_out.succeeded);
            ioc.restart();

            batch_state st{
                &srv_sock, rx.data(), chunk_sz, tx.size(), 0, 0, &fn_batch_ops};
            auto r_out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    make_fn_batch(&st),
                    ex::prop{exec::get_frame_allocator, frame_alloc}));
            corosio_exec::check(r_out.succeeded);
            total_read += st.batch_read;
            ioc.restart();
        }

        auto t1 = std::chrono::steady_clock::now();
        corosio_exec::check(total_read == total_ops * chunk_sz);
        corosio_exec::check(fn_batch_ops >= total_ops);
        double ns_per_op =
            std::chrono::duration<double, std::nano>(t1 - t0).count() /
            static_cast<double>(fn_batch_ops);
        return std::tuple{ns_per_op, audit.calls(), fn_batch_ops};
    };

    auto bench_exec_function_per_op = [&]() -> std::tuple<double, std::size_t, std::size_t> {
        corosio::io_context ioc;
        auto [ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!ec);
        ioc.restart();

        std::array<char, chunk_sz * chunks_per_batch> tx{};
        tx.fill('F');
        std::array<char, chunk_sz> rx{};

        using fn_sigs_t = ex::completion_signatures<
            ex::set_value_t(),
            ex::set_error_t(std::error_code),
            ex::set_error_t(std::exception_ptr),
            ex::set_stopped_t()>;
        using fn_queries_t = exec::queries<
            corosio_exec::io_scheduler(ex::get_start_scheduler_t) noexcept,
            corosio_exec::io_scheduler(ex::get_scheduler_t) noexcept,
            std::pmr::polymorphic_allocator<std::byte>(
                exec::get_frame_allocator_t) noexcept>;
        using fn_read_t = exec::function<
            ex::sender_tag(
                corosio::tcp_socket*,
                capy::mutable_buffer,
                std::size_t*),
            fn_sigs_t,
            fn_queries_t>;

        std::pmr::polymorphic_allocator<std::byte> frame_alloc(
            capy::get_recycling_memory_resource());

        auto make_read_loop = [&](
                                  std::size_t target_bytes,
                                  std::size_t& batch_read,
                                  std::size_t& nread,
                                  std::size_t& op_counter) {
            auto* sock_p = &srv_sock;
            auto* rx_p = rx.data();
            auto cap = chunk_sz;
            auto* batch_p = &batch_read;
            auto* nread_p = &nread;
            auto* ops_p = &op_counter;
            return exec::repeat_until(
                ex::let_value(
                    ex::just(),
                    [sock_p, rx_p, cap, target_bytes, batch_p, nread_p]() {
                        auto rem = std::min(cap, target_bytes - *batch_p);
                        auto* sock_arg = sock_p;
                        auto* nread_arg = nread_p;
                        return fn_read_t(
                            std::move(sock_arg),
                            capy::mutable_buffer(rx_p, rem),
                            std::move(nread_arg),
                            [](corosio::tcp_socket* s,
                               capy::mutable_buffer b,
                               std::size_t* out_n) {
                                return corosio_exec::async_read_some(*s, b, out_n);
                            });
                    })
                | ex::then([target_bytes, batch_p, nread_p, ops_p]() noexcept {
                    corosio_exec::check(*nread_p > 0);
                    ++(*ops_p);
                    *batch_p += *nread_p;
                    *nread_p = 0;
                    return *batch_p >= target_bytes;
                }));
        };

        // Warm recycling allocator for fn_read_t frame size
        {
            auto w_out = corosio_exec::run_sender(
                ioc,
                corosio_exec::async_write(
                    cli_sock, capy::const_buffer(tx.data(), chunk_sz)));
            corosio_exec::check(w_out.succeeded);
            ioc.restart();

            std::size_t warm_read = 0;
            std::size_t warm_n = 0;
            std::size_t warm_ops = 0;
            auto r_out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    make_read_loop(chunk_sz, warm_read, warm_n, warm_ops),
                    ex::prop{exec::get_frame_allocator, frame_alloc}));
            corosio_exec::check(r_out.succeeded && warm_read == chunk_sz);
            ioc.restart();
        }

        std::size_t total_read = 0;
        std::size_t fn_op_reads = 0;
        scoped_new_audit audit;
        auto t0 = std::chrono::steady_clock::now();

        for(int b = 0; b < num_batches; ++b)
        {
            auto w_out = corosio_exec::run_sender(
                ioc,
                corosio_exec::async_write(
                    cli_sock, capy::const_buffer(tx.data(), tx.size())));
            corosio_exec::check(w_out.succeeded);
            ioc.restart();

            std::size_t batch_read = 0;
            std::size_t nread = 0;
            auto r_out = corosio_exec::run_sender(
                ioc,
                ex::write_env(
                    make_read_loop(tx.size(), batch_read, nread, fn_op_reads),
                    ex::prop{exec::get_frame_allocator, frame_alloc}));
            corosio_exec::check(r_out.succeeded);
            total_read += batch_read;
            ioc.restart();
        }

        auto t1 = std::chrono::steady_clock::now();
        corosio_exec::check(total_read == total_ops * chunk_sz);
        corosio_exec::check(fn_op_reads >= total_ops);
        double ns_per_op =
            std::chrono::duration<double, std::nano>(t1 - t0).count() /
            static_cast<double>(fn_op_reads);
        return std::tuple{ns_per_op, audit.calls(), fn_op_reads};
    };

    auto [capy_ns, capy_allocs, capy_ops] = bench_capy_task();
    auto [stdexec_ns, stdexec_allocs, stdexec_ops] = bench_pure_stdexec();
    auto [fn_batch_ns, fn_batch_allocs, fn_batch_ops] = bench_exec_function_batch();
    auto [fn_op_ns, fn_op_allocs, fn_op_ops] = bench_exec_function_per_op();

    corosio_exec::check(capy_allocs == 0);
    corosio_exec::check(stdexec_allocs == 0);
    corosio_exec::check(fn_batch_allocs == 0);
    corosio_exec::check(fn_op_allocs == 0);

    std::cout << std::fixed << std::setprecision(1)
              << "[Demo 4c] Pre-filled socket fast-path (" << capy_ops
              << " capy reads, " << stdexec_ops << " stdexec reads, "
              << fn_batch_ops << " fn-batch reads, " << fn_op_ops
              << " fn-op reads; max " << chunk_sz << "B/read): "
              << "capy::task=" << capy_ns << " ns/op (allocs=" << capy_allocs
              << "), pure stdexec=" << stdexec_ns
              << " ns/op (allocs=" << stdexec_allocs
              << "), exec::function(batch)=" << fn_batch_ns
              << " ns/op (allocs=" << fn_batch_allocs
              << "), exec::function(per-op)=" << fn_op_ns
              << " ns/op (allocs=" << fn_op_allocs << ")\n";
}

// Supplies a pmr allocator and records the frame allocator installed when
// it is called. A coroutine it starts there must not take its frame from
// that allocator, which the frame can outlive.
struct frame_allocator_probe
{
    using receiver_concept = ex::receiver_t;

    using executor_type = corosio::io_context::executor_type;

    struct env_t
    {
        executor_type ctx_ex;
        std::pmr::polymorphic_allocator<std::byte> alloc;

        auto query(corosio_exec::get_context_executor_t const&) const noexcept
            -> executor_type const&
        {
            return ctx_ex;
        }

        auto query(ex::get_allocator_t const&) const noexcept
            -> std::pmr::polymorphic_allocator<std::byte>
        {
            return alloc;
        }
    };

    env_t env;
    std::pmr::memory_resource** seen;
    bool* called;

    auto get_env() const noexcept -> env_t
    {
        return env;
    }

    void record() noexcept
    {
        *seen = capy::get_current_frame_allocator();
        *called = true;
    }

    void set_value() && noexcept { record(); }
    void set_error(std::error_code) && noexcept { record(); }
    void set_error(std::exception_ptr) && noexcept { record(); }
    void set_stopped() && noexcept { record(); }
};

void test_receiver_runs_without_frame_allocator()
{
    std::pmr::monotonic_buffer_resource arena;
    std::pmr::polymorphic_allocator<std::byte> alloc(&arena);
    auto* outer = std::pmr::new_delete_resource();

    // 4d-1: completion inside start(), where the bridge installs the
    // receiver's allocator for frames made during await_suspend
    {
        corosio::io_context ioc;
        std::pmr::memory_resource* seen = &arena;
        bool called = false;
        auto op = ex::connect(
            corosio_exec::async_delay(std::chrono::milliseconds(0)),
            frame_allocator_probe{
                {ioc.get_executor(), alloc}, &seen, &called});
        capy::set_current_frame_allocator(outer);
        ex::start(op);
        corosio_exec::check(called && seen == nullptr);
        corosio_exec::check(capy::get_current_frame_allocator() == outer);
    }

    // 4d-2: completion after the delay is posted and run
    {
        corosio::io_context ioc;
        std::pmr::memory_resource* seen = &arena;
        bool called = false;
        auto op = ex::connect(
            corosio_exec::async_delay(std::chrono::milliseconds(1)),
            frame_allocator_probe{
                {ioc.get_executor(), alloc}, &seen, &called});
        capy::set_current_frame_allocator(outer);
        ex::start(op);
        ioc.run();
        corosio_exec::check(called && seen == nullptr);
        corosio_exec::check(capy::get_current_frame_allocator() == outer);
    }

    // 4d-3: completion from an in-place abandon when the io_context is
    // destroyed with the delay still pending, by a caller that has the
    // receiver's allocator installed
    {
        using op_t = decltype(ex::connect(
            corosio_exec::async_delay(std::chrono::seconds(60)),
            std::declval<frame_allocator_probe>()));
        std::pmr::memory_resource* seen = &arena;
        bool called = false;
        corosio_exec::lazy_op<op_t> op;
        {
            corosio::io_context ioc;
            ex::start(op.emplace_from([&] {
                return ex::connect(
                    corosio_exec::async_delay(std::chrono::seconds(60)),
                    frame_allocator_probe{
                        {ioc.get_executor(), alloc}, &seen, &called});
            }));
            capy::set_current_frame_allocator(&arena);
        }
        corosio_exec::check(called && seen == nullptr);
        corosio_exec::check(capy::get_current_frame_allocator() == &arena);
    }

    capy::set_current_frame_allocator(nullptr);
    std::cout << "[Demo 4d] receivers run without the chain's frame allocator\n";
}

} // namespace

int main()
{
    test_pmr_propagation_and_foreign_scheduler();
    test_sizeof_and_allocation_audit();
    test_prefilled_socket_fastpath_benchmark();
    test_receiver_runs_without_frame_allocator();
    return EXIT_SUCCESS;
}
