//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Demo 5: Structured Dynamic Concurrency with counting_scope
//
// Part 5a: stdexec::counting_scope + stdexec::spawn driving a runtime-sized
//          batch of pure-sender loopback tcp_socket sessions (zero coroutines),
//          plus scope.request_stop() cancellation and scope.join().
// Part 5b: corosio_exec::counting_scope (capy::root_work_base, zero trampoline
//          coroutine frames) managing mixed dynamic socket sessions and
//          stdexec::bulk work via await_sender, sibling stop on exception, and
//          mid-flight ~io_context() teardown unwinding innermost-first.

#include "corosio_exec.hpp"

#include <boost/corosio/tcp_server.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <exec/static_thread_pool.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;
using namespace std::chrono_literals;

/*
    Demo 5 overview:
    - Part 5a pairs stdexec::counting_scope and stdexec::spawn with
      io_scheduler::schedule() and upon_error adapters so dynamic pure-sender
      sessions meet spawn's no-error completion requirement.
    - Part 5b exercises corosio_exec::counting_scope backed by
      capy::root_work_base across normal scope.join(), sibling stop on
      exception, and abrupt ~io_context() teardown: during abandonment,
      child socket branches unwind c -> b -> a and the last completed branch
      resets joiner_, destroying the parked orchestrator frame without
      resuming join() and leaving ~counting_scope() with count == 0.
*/

namespace {

// Loopback server answering "echo:<id>\n" -> "ack:<id>\n" and holding "hold\n".
class scope_test_worker final : public corosio::tcp_server::worker_base
{
    corosio::io_context& ioc_;
    corosio::tcp_socket sock_;

public:
    explicit scope_test_worker(corosio::io_context& ioc)
        : ioc_(ioc)
        , sock_(ioc)
    {
    }

    corosio::tcp_socket& socket() override { return sock_; }

    void run(corosio::tcp_server::launcher launch) override
    {
        launch(ioc_.get_executor(), handle());
    }

private:
    capy::task<void> handle()
    {
        std::string req;
        char buf[64];
        for(;;)
        {
            auto [ec, n] = co_await sock_.read_some(
                capy::mutable_buffer(buf, sizeof(buf)));
            req.append(buf, n);
            if(req.find('\n') != std::string::npos || ec)
                break;
        }

        if(req.starts_with("hold\n"))
        {
            std::ignore = co_await corosio::delay(5000ms);
            sock_.close();
            co_return;
        }

        if(req.starts_with("echo:"))
        {
            std::string reply = "ack:" + req.substr(5);
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(reply.data(), reply.size()));
        }
        sock_.close();
    }
};

// ---------------------------------------------------------------------------
// Part 5a: stdexec::counting_scope + stdexec::spawn with pure-sender sockets
// ---------------------------------------------------------------------------

void test_stdexec_counting_scope()
{
    // 5a-1: Runtime-determined batch of pure-sender TCP client sessions
    {
        corosio::io_context ioc;
        corosio_exec::io_scheduler io_sched(ioc);
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<scope_test_worker>> workers;
        for(int i = 0; i < 6; ++i)
            workers.push_back(std::make_unique<scope_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        constexpr std::size_t batch_size = 5;

        struct sender_session
        {
            corosio::tcp_socket sock;
            std::string req;
            std::array<char, 64> rx{};
            std::size_t nread = 0;
            std::string reply;
            bool ok = false;

            sender_session(corosio::io_context& ctx, std::size_t id)
                : sock(ctx)
                , req("echo:session-" + std::to_string(id) + "\n")
            {
            }
        };

        std::deque<sender_session> sessions;
        for(std::size_t i = 0; i < batch_size; ++i)
            sessions.emplace_back(ioc, i);

        ex::counting_scope scope;

        for(std::size_t i = 0; i < batch_size; ++i)
        {
            auto& st = sessions[i];
            auto client_pipe =
                corosio_exec::async_connect(st.sock, ep)
                | ex::let_value([&st]() {
                    return corosio_exec::async_write(
                        st.sock, capy::const_buffer(st.req.data(), st.req.size()));
                })
                | ex::let_value([&st]() {
                    return exec::repeat_until(
                        ex::let_value(ex::just(), [&st]() {
                            return corosio_exec::async_read_some(
                                st.sock,
                                capy::mutable_buffer(st.rx.data(), st.rx.size()),
                                &st.nread);
                        })
                        | ex::then([&st]() noexcept {
                            st.reply.append(st.rx.data(), st.nread);
                            st.nread = 0;
                            return st.reply.find('\n') != std::string::npos;
                        })
                        | ex::upon_error([&st](auto&&) noexcept {
                            if(st.nread > 0)
                            {
                                st.reply.append(st.rx.data(), st.nread);
                                st.nread = 0;
                            }
                            return true;
                        }));
                })
                | ex::then([&st]() noexcept {
                    st.ok = true;
                    st.sock.close();
                });

            ex::spawn(
                ex::starts_on(io_sched, std::move(client_pipe))
                | ex::upon_error([&st](auto&&) noexcept {
                    st.sock.close();
                }),
                scope.get_token());
        }

        corosio_exec::sender_outcome join_out;
        auto join_op = ex::connect(
            ex::starts_on(io_sched, scope.join()),
            corosio_exec::make_outcome_receiver(
                io_sched, &join_out, [&]() noexcept { srv.stop(); }));
        ex::start(join_op);

        ioc.run();
        srv.join();

        corosio_exec::check(join_out.succeeded);
        for(std::size_t i = 0; i < batch_size; ++i)
        {
            corosio_exec::check(sessions[i].ok);
            corosio_exec::check(
                sessions[i].reply ==
                "ack:session-" + std::to_string(i) + "\n");
        }
    }

    // 5a-2: scope.request_stop() cancels all live spawned pure-sender socket reads
    {
        corosio::io_context ioc;
        corosio_exec::io_scheduler io_sched(ioc);
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<scope_test_worker>> workers;
        for(int i = 0; i < 4; ++i)
            workers.push_back(std::make_unique<scope_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        constexpr std::size_t num_hold = 3;

        struct hold_session
        {
            corosio::tcp_socket sock;
            std::string req = "hold\n";
            std::array<char, 16> rx{};
            std::size_t nread = 0;
            bool stopped = false;

            explicit hold_session(corosio::io_context& ctx)
                : sock(ctx)
            {
            }
        };

        std::deque<hold_session> sessions;
        for(std::size_t i = 0; i < num_hold; ++i)
            sessions.emplace_back(ioc);

        ex::counting_scope scope;
        std::atomic<std::size_t> stopped_count{0};

        for(std::size_t i = 0; i < num_hold; ++i)
        {
            auto& st = sessions[i];
            auto hold_pipe =
                corosio_exec::async_connect(st.sock, ep)
                | ex::let_value([&st]() {
                    return corosio_exec::async_write(
                        st.sock, capy::const_buffer(st.req.data(), st.req.size()));
                })
                | ex::let_value([&st]() {
                    return corosio_exec::async_read_some(
                        st.sock,
                        capy::mutable_buffer(st.rx.data(), st.rx.size()),
                        &st.nread);
                })
                | ex::let_stopped([&st, &stopped_count]() noexcept {
                    st.stopped = true;
                    stopped_count.fetch_add(1, std::memory_order_relaxed);
                    st.sock.close();
                    return ex::just_stopped();
                });

            ex::spawn(
                ex::starts_on(io_sched, std::move(hold_pipe))
                | ex::upon_error([&st](auto&&) noexcept {
                    st.sock.close();
                }),
                scope.get_token());
        }

        corosio_exec::sender_outcome timer_out;
        auto op_stop = ex::connect(
            ex::starts_on(
                io_sched,
                corosio_exec::async_delay(35ms)
                | ex::then([&scope]() noexcept { scope.request_stop(); })),
            corosio_exec::make_outcome_receiver(io_sched, &timer_out));

        corosio_exec::sender_outcome join_out;
        auto op_join = ex::connect(
            ex::starts_on(io_sched, scope.join()),
            corosio_exec::make_outcome_receiver(
                io_sched, &join_out, [&]() noexcept { srv.stop(); }));

        ex::start(op_stop);
        ex::start(op_join);
        ioc.run();
        srv.join();

        corosio_exec::check(timer_out.succeeded);
        corosio_exec::check(join_out.succeeded);
        corosio_exec::check(stopped_count.load() == num_hold);
        for(auto const& s : sessions)
            corosio_exec::check(s.stopped);
    }

    std::cout << "[Demo 5a] stdexec::counting_scope + spawn pure-sender sockets + request_stop verified\n";
}

// ---------------------------------------------------------------------------
// Part 5b: corosio_exec::counting_scope (P4172 root_work_base) over sockets
// ---------------------------------------------------------------------------

struct unwind_probe
{
    std::vector<std::string>* log = nullptr;
    char const* label = nullptr;

    unwind_probe(std::vector<std::string>& l, char const* name) noexcept
        : log(&l)
        , label(name)
    {
    }

    unwind_probe(unwind_probe&& o) noexcept
        : log(std::exchange(o.log, nullptr))
        , label(o.label)
    {
    }

    unwind_probe(unwind_probe const&) = delete;
    unwind_probe& operator=(unwind_probe const&) = delete;
    unwind_probe& operator=(unwind_probe&&) = delete;

    ~unwind_probe()
    {
        if(log)
            log->emplace_back(label);
    }
};

capy::task<void> scope_deep_c(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    std::atomic<int>& connected_count)
{
    unwind_probe probe_c(unwind_log, "c local");
    corosio::tcp_socket sock(ioc);
    auto [cec] = co_await sock.connect(remote_ep);
    corosio_exec::check(!cec);
    connected_count.fetch_add(1, std::memory_order_acq_rel);
    char buf[8]{};
    std::ignore = co_await sock.read_some(capy::mutable_buffer(buf, sizeof(buf)));
}

capy::task<void> scope_deep_b(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    std::atomic<int>& connected_count)
{
    unwind_probe probe_b(unwind_log, "b local");
    co_await scope_deep_c(ioc, remote_ep, unwind_log, connected_count);
}

capy::task<void> scope_deep_a(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    std::atomic<int>& connected_count)
{
    unwind_probe probe_a(unwind_log, "a local");
    co_await scope_deep_b(ioc, remote_ep, unwind_log, connected_count);
}

void test_root_work_counting_scope()
{
    exec::static_thread_pool compute_pool(2);

    // 5b-1: Dynamic mixed sessions (capy::task sockets + stdexec::bulk compute)
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<scope_test_worker>> workers;
        for(int i = 0; i < 4; ++i)
            workers.push_back(std::make_unique<scope_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        std::atomic<int> completed{0};
        std::atomic<int> compute_sum{0};

        auto orchestrator = [&]() -> capy::task<void> {
            corosio_exec::counting_scope scope;

            for(int i = 0; i < 4; ++i)
            {
                if(i % 2 == 0)
                {
                    scope.spawn(
                        ioc.get_executor(),
                        [](corosio::io_context& ctx,
                           corosio::endpoint dest,
                           int id,
                           std::atomic<int>& done) -> capy::task<void> {
                            corosio::tcp_socket sock(ctx);
                            auto [cec] = co_await sock.connect(dest);
                            corosio_exec::check(!cec);
                            std::string msg = "echo:root-" + std::to_string(id) + "\n";
                            auto [wec, wn] = co_await capy::write(
                                sock, capy::const_buffer(msg.data(), msg.size()));
                            corosio_exec::check(!wec && wn == msg.size());
                            std::string reply;
                            char buf[64]{};
                            for(;;)
                            {
                                auto [rec, rn] = co_await sock.read_some(
                                    capy::mutable_buffer(buf, sizeof(buf)));
                                reply.append(buf, rn);
                                if(reply.find('\n') != std::string::npos || rec)
                                {
                                    corosio_exec::check(
                                        !rec || rec == capy::cond::eof);
                                    break;
                                }
                            }
                            corosio_exec::check(
                                reply ==
                                "ack:root-" + std::to_string(id) + "\n");
                            sock.close();
                            done.fetch_add(1, std::memory_order_relaxed);
                        }(ioc, ep, i, completed));
                }
                else
                {
                    scope.spawn(
                        ioc.get_executor(),
                        [](corosio::io_context& ctx,
                           exec::static_thread_pool& pool,
                           corosio::endpoint dest,
                           int id,
                           std::atomic<int>& done,
                           std::atomic<int>& sum_out) -> capy::task<void> {
                            corosio::tcp_socket sock(ctx);
                            auto [cec] = co_await sock.connect(dest);
                            corosio_exec::check(!cec);

                            // Mix stdexec::bulk compute inside spawned socket branch
                            int partial[4]{};
                            auto v = co_await corosio_exec::await_sender(
                                ex::starts_on(pool.get_scheduler(), ex::just())
                                | ex::bulk(ex::par, 4, [&partial, id](int k) noexcept {
                                    partial[k] = id + k + 1;
                                })
                                | ex::then([&partial]() noexcept {
                                    return partial[0] + partial[1] + partial[2] + partial[3];
                                }));
                            sum_out.fetch_add(v, std::memory_order_relaxed);

                            std::string msg = "echo:mix-" + std::to_string(id) + "\n";
                            auto [wec, wn] = co_await capy::write(
                                sock, capy::const_buffer(msg.data(), msg.size()));
                            corosio_exec::check(!wec && wn == msg.size());
                            std::string reply;
                            char buf[64]{};
                            for(;;)
                            {
                                auto [rec, rn] = co_await sock.read_some(
                                    capy::mutable_buffer(buf, sizeof(buf)));
                                reply.append(buf, rn);
                                if(reply.find('\n') != std::string::npos || rec)
                                {
                                    corosio_exec::check(
                                        !rec || rec == capy::cond::eof);
                                    break;
                                }
                            }
                            corosio_exec::check(
                                reply ==
                                "ack:mix-" + std::to_string(id) + "\n");
                            sock.close();
                            done.fetch_add(1, std::memory_order_relaxed);
                        }(ioc, compute_pool, ep, i, completed, compute_sum));
                }
            }

            co_await scope.join();
            srv.stop();
        };

        capy::run_async(ioc.get_executor())(orchestrator());
        ioc.run();
        srv.join();

        corosio_exec::check(completed.load() == 4);
        corosio_exec::check(compute_sum.load() == (1 + 2 + 3 + 4 + 1 * 4) + (1 + 2 + 3 + 4 + 3 * 4));
    }

    // 5b-2: Exception in one branch triggers stop_source to cancel live sibling socket
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<scope_test_worker>> workers;
        for(int i = 0; i < 2; ++i)
            workers.push_back(std::make_unique<scope_test_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        bool sibling_canceled = false;
        bool joined_caught = false;

        auto orchestrator = [](
            corosio::io_context& ctx,
            corosio::tcp_server& server,
            corosio::endpoint dest,
            bool& sib_canceled,
            bool& caught) -> capy::task<void> {
            corosio_exec::counting_scope scope;
            bool sibling_reading = false;

            scope.spawn(
                ctx.get_executor(),
                [](corosio::io_context& c,
                   corosio::endpoint ep_dest,
                   bool& out_reading,
                   bool& out_canceled) -> capy::task<void> {
                    corosio::tcp_socket sock(c);
                    auto [cec] = co_await sock.connect(ep_dest);
                    corosio_exec::check(!cec);
                    std::string hold = "hold\n";
                    auto [wec, wn] = co_await capy::write(
                        sock, capy::const_buffer(hold.data(), hold.size()));
                    corosio_exec::check(!wec && wn == hold.size());
                    out_reading = true;
                    char buf;
                    auto [rec, rn] = co_await sock.read_some(
                        capy::mutable_buffer(&buf, 1));
                    out_canceled = (rec == capy::cond::canceled);
                    sock.close();
                }(ctx, dest, sibling_reading, sib_canceled));

            scope.spawn(
                ctx.get_executor(),
                [](bool const& ready_flag) -> capy::task<void> {
                    while(!ready_flag)
                        std::ignore = co_await corosio::delay(2ms);
                    std::ignore = co_await corosio::delay(10ms);
                    throw std::runtime_error("scope_branch_boom");
                }(sibling_reading));

            try
            {
                co_await scope.join();
            }
            catch(std::runtime_error const& e)
            {
                caught =
                    std::string_view(e.what()) == "scope_branch_boom";
            }

            server.stop();
        };

        capy::run_async(ioc.get_executor())(
            orchestrator(ioc, srv, ep, sibling_canceled, joined_caught));
        ioc.run();
        srv.join();

        corosio_exec::check(sibling_canceled);
        corosio_exec::check(joined_caught);
    }

    // 5b-3: Abrupt ~io_context() unwinds spawned socket branches innermost-first
    // and unwinds the caller suspended on scope.join() without std::terminate.
    {
        corosio_exec::tracking_memory_resource mr;
        std::vector<std::string> unwind_log;

        corosio::io_context remote_ioc;
        corosio::tcp_acceptor acc(
            remote_ioc,
            corosio::endpoint(corosio::ipv4_address::loopback(), 0));
        auto remote_ep = acc.local_endpoint();
        std::array<corosio::tcp_socket, 2> remote_peers{
            corosio::tcp_socket(remote_ioc),
            corosio::tcp_socket(remote_ioc)};
        std::atomic<int> accepted_count{0};

        capy::run_async(remote_ioc.get_executor())(
            [](corosio::tcp_acceptor& acceptor,
               std::array<corosio::tcp_socket, 2>& peers,
               std::atomic<int>& accepted) -> capy::task<> {
                for(int i = 0; i < 2; ++i)
                {
                    auto [ec] = co_await acceptor.accept(
                        peers[static_cast<std::size_t>(i)]);
                    if(!ec)
                        accepted.fetch_add(1, std::memory_order_acq_rel);
                }
            }(acc, remote_peers, accepted_count));

        std::optional<corosio::io_context> client_ioc;
        client_ioc.emplace();
        std::atomic<int> connected_count{0};
        std::pmr::polymorphic_allocator<std::byte> alloc(&mr);

        auto make_orchestrator = [&]() -> capy::task<void> {
            return [](
                corosio::io_context& ctx,
                corosio::endpoint ep_dest,
                std::vector<std::string>& log_out,
                std::atomic<int>& conn_out) -> capy::task<void> {
                corosio_exec::counting_scope scope;
                std::exception_ptr spawn_err;
                try
                {
                    scope.spawn(
                        ctx.get_executor(),
                        scope_deep_a(ctx, ep_dest, log_out, conn_out));
                    scope.spawn(
                        ctx.get_executor(),
                        scope_deep_a(ctx, ep_dest, log_out, conn_out));
                }
                catch(...)
                {
                    spawn_err = std::current_exception();
                }
                if(spawn_err)
                    scope.request_stop();
                co_await scope.join();
                if(spawn_err)
                    std::rethrow_exception(spawn_err);
            }(*client_ioc, remote_ep, unwind_log, connected_count);
        };

        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::write_env(
                corosio_exec::defer_awaitable(make_orchestrator),
                ex::prop{ex::get_allocator, alloc}),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{*client_ioc}, &out));
        ex::start(op);

        while(connected_count.load(std::memory_order_acquire) < 2 ||
              accepted_count.load(std::memory_order_acquire) < 2)
        {
            std::ignore = remote_ioc.poll();
            std::ignore = client_ioc->poll();
        }
        corosio_exec::check(mr.live_blocks.load() > 0);
        corosio_exec::check(unwind_log.empty());

        client_ioc.reset();

        corosio_exec::check(out.stopped);
        corosio_exec::check(mr.live_blocks.load() == 0);
        corosio_exec::check(mr.allocs.load() == mr.deallocs.load());
        corosio_exec::check(unwind_log == std::vector<std::string>{
            "c local", "b local", "a local",
            "c local", "b local", "a local"
        });

        for(auto& p : remote_peers)
            p.close();
        acc.close();
        remote_ioc.restart();
        remote_ioc.run();
    }

    std::cout << "[Demo 5b] root_work_base counting_scope (mixed + exception + ~io_context) verified\n";
}

} // namespace

int main()
{
    test_stdexec_counting_scope();
    test_root_work_counting_scope();
    return EXIT_SUCCESS;
}
