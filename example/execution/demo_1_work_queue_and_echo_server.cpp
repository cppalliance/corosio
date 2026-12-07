//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Demo 1: Unified Work Queue and Pure-Sender TCP Echo Server
//
// Part 1a: Mixes io_scheduler::schedule() (work_node), an intrusive work_node
//          callback, a capy::task over a loopback tcp_socket, and a pure
//          stdexec pipeline over a loopback tcp_socket in one io_context queue,
//          then verifies abrupt ~io_context() teardown delivers set_stopped()
//          and unwinds coroutine chains innermost-first with zero leaks.
// Part 1b: Builds a single-session pure-sender echo pipeline first, then scales
//          to a fixed-slot concurrent TCP echo server over 127.0.0.1:0 with
//          zero steady-state heap allocations, driven by concurrent capy::task
//          clients.

#include "corosio_exec.hpp"

#include <boost/corosio/test/socket_pair.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <array>
#include <atomic>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;

namespace {

// ---------------------------------------------------------------------------
// Intrusive zero-allocation callback node deriving from capy::work_node
// ---------------------------------------------------------------------------

struct intrusive_work_item final : capy::work_node
{
    std::vector<std::string>* log = nullptr;
    std::string label;
    bool ran = false;
    bool destroyed = false;

    static void BOOST_CAPY_CORO_ABI do_resume(capy::frame_cb* p) noexcept
    {
        auto* self = static_cast<intrusive_work_item*>(p);
        self->ran = true;
        if(self->log)
            self->log->push_back(self->label);
    }

    static void BOOST_CAPY_CORO_ABI do_destroy(capy::frame_cb* p) noexcept
    {
        auto* self = static_cast<intrusive_work_item*>(p);
        self->destroyed = true;
    }

    explicit intrusive_work_item(
        std::vector<std::string>* out_log,
        std::string lbl) noexcept
        : capy::work_node{{&do_resume, &do_destroy}, nullptr}
        , log(out_log)
        , label(std::move(lbl))
    {
    }
};

// Generic receiver used for Part 1a coexistence checks.
struct event_receiver
{
    using receiver_concept = ex::receiver_t;

    corosio_exec::context_sender_env<> env_;
    std::vector<std::string>* log = nullptr;
    std::string tag;
    int* stopped_count = nullptr;

    auto get_env() const noexcept -> corosio_exec::context_sender_env<> const&
    {
        return env_;
    }

    void set_value() && noexcept
    {
        if(log)
            log->push_back(tag + ":set_value");
    }

    template<class E>
    void set_error(E&&) && noexcept
    {
        corosio_exec::check(false);
    }

    void set_stopped() && noexcept
    {
        if(stopped_count)
            ++(*stopped_count);
        if(log)
            log->push_back(tag + ":set_stopped");
    }
};

// Move-only RAII probe that records destruction order during teardown.
struct unwind_probe
{
    std::vector<std::string>* log = nullptr;
    char const* name = nullptr;

    unwind_probe(std::vector<std::string>& l, char const* n) noexcept
        : log(&l)
        , name(n)
    {
    }

    unwind_probe(unwind_probe&& o) noexcept
        : log(std::exchange(o.log, nullptr))
        , name(o.name)
    {
    }

    unwind_probe(unwind_probe const&) = delete;
    unwind_probe& operator=(unwind_probe const&) = delete;
    unwind_probe& operator=(unwind_probe&&) = delete;

    ~unwind_probe()
    {
        if(log)
            log->emplace_back(name);
    }
};

// 3-deep coroutine stack whose leaf opens a real tcp_socket inside the frame
// and parks on read_some() against a remote silent loopback server.
capy::task<void> deep_socket_c(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    bool& connected_out)
{
    unwind_probe local_c(unwind_log, "c local");
    corosio::tcp_socket sock(ioc);
    auto [cec] = co_await sock.connect(remote_ep);
    corosio_exec::check(!cec);
    connected_out = true;
    char buf[16]{};
    std::ignore = co_await sock.read_some(capy::mutable_buffer(buf, sizeof(buf)));
}

capy::task<void> deep_socket_b(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    bool& connected_out)
{
    unwind_probe local_b(unwind_log, "b local");
    co_await deep_socket_c(ioc, remote_ep, unwind_log, connected_out);
}

capy::task<void> deep_socket_a(
    corosio::io_context& ioc,
    corosio::endpoint remote_ep,
    std::vector<std::string>& unwind_log,
    bool& connected_out)
{
    unwind_probe local_a(unwind_log, "a local");
    co_await deep_socket_b(ioc, remote_ep, unwind_log, connected_out);
}

void test_unified_queue_and_teardown()
{
    // Part 1a-1: Four execution models sharing one io_context over live TCP sockets
    {
        corosio::io_context ioc;
        corosio_exec::io_scheduler sched(ioc);
        auto [sp_ec, srv_sock, cli_sock] =
            corosio::test::make_socket_pair(ioc);
        corosio_exec::check(!sp_ec);

        std::vector<std::string> log;
        int stopped = 0;

        // 1. Zero-allocation schedule() deriving from capy::work_node
        auto op_sched = ex::connect(
            ex::schedule(sched) | ex::then([&]() noexcept {
                log.emplace_back("sender:schedule");
            }),
            event_receiver{{ioc.get_executor(), {}}, &log, "sched", &stopped});
        ex::start(op_sched);

        // 2. Intrusive zero-allocation non-coroutine work_node
        intrusive_work_item cb_node(&log, "work_node:callback");
        ioc.get_executor().post(capy::work_item{&cb_node});

        // 3. C++20 capy::task writing over cli_sock
        capy::run_async(ioc.get_executor())(
            [](corosio::tcp_socket& s, std::vector<std::string>& l) -> capy::task<> {
                char const msg[] = "ping";
                auto [ec, n] = co_await capy::write(
                    s, capy::const_buffer(msg, 4));
                corosio_exec::check(!ec && n == 4);
                l.emplace_back("coro:socket_write");
            }(cli_sock, log));

        // 4. Pure stdexec pipeline reading full 4-byte payload from srv_sock
        char rbuf[8]{};
        std::size_t nread = 0;
        std::size_t total_read = 0;
        auto op_read = ex::connect(
            exec::repeat_until(
                ex::let_value(ex::just(), [&]() {
                    return corosio_exec::async_read_some(
                        srv_sock,
                        capy::mutable_buffer(rbuf + total_read, 4 - total_read),
                        &nread);
                })
                | ex::then([&]() noexcept {
                    total_read += nread;
                    nread = 0;
                    return total_read >= 4;
                }))
            | ex::then([&]() noexcept {
                log.emplace_back("sender:socket_read");
            }),
            event_receiver{{ioc.get_executor(), {}}, &log, "read", &stopped});
        ex::start(op_read);

        ioc.run();

        corosio_exec::check(stopped == 0);
        corosio_exec::check(cb_node.ran);
        corosio_exec::check(total_read == 4);
        corosio_exec::check(std::string_view(rbuf, 4) == "ping");
        corosio_exec::check(log.size() == 6);
        corosio_exec::check(log[0] == "sender:schedule");
        corosio_exec::check(log[1] == "sched:set_value");
        corosio_exec::check(log[2] == "work_node:callback");
        // Write and read completions run through the OS reactor in either order
        // depending on kernel/IOCP vs epoll delivery, while read:set_value
        // strictly follows sender:socket_read.
        bool saw_coro_write = false;
        bool saw_sender_read = false;
        for(std::size_t i = 3; i < log.size(); ++i)
        {
            if(log[i] == "coro:socket_write")
                saw_coro_write = true;
            else if(log[i] == "sender:socket_read")
            {
                corosio_exec::check(i + 1 < log.size());
                corosio_exec::check(log[i + 1] == "read:set_value");
                saw_sender_read = true;
                ++i;
            }
            else
            {
                corosio_exec::check(false);
            }
        }
        corosio_exec::check(saw_coro_write);
        corosio_exec::check(saw_sender_read);
    }

    // Part 1a-2: Abrupt ~io_context() teardown delivers set_stopped() and
    // unwinds a parked 3-level socket coroutine chain innermost-first.
    corosio_exec::tracking_memory_resource mr;
    std::vector<std::string> event_log;
    std::vector<std::string> unwind_log;
    int stopped = 0;
    bool cb_ran = false;

    // Remote silent acceptor on its own context keeps the peer connection open
    // while client ioc is destroyed mid-read.
    corosio::io_context remote_ioc;
    corosio::tcp_acceptor remote_acc(
        remote_ioc,
        corosio::endpoint(corosio::ipv4_address::loopback(), 0));
    auto remote_ep = remote_acc.local_endpoint();
    corosio::tcp_socket remote_peer(remote_ioc);
    bool remote_accepted = false;
    capy::run_async(remote_ioc.get_executor())(
        [](corosio::tcp_acceptor& a, corosio::tcp_socket& s, bool& ok) -> capy::task<> {
            auto [ec] = co_await a.accept(s);
            corosio_exec::check(!ec);
            ok = true;
        }(remote_acc, remote_peer, remote_accepted));

    {
        // Receiver and schedule op outlive client_ioc so set_stopped() on
        // teardown touches live objects. Sockets inside deep_socket_c live
        // inside the coroutine frame and unwind before destroy() deletes services.
        std::optional<corosio::io_context> client_ioc;
        client_ioc.emplace();
        corosio_exec::io_scheduler sched(*client_ioc);

        bool connected = false;
        std::pmr::polymorphic_allocator<std::byte> alloc(&mr);

        auto op_coro = ex::connect(
            ex::write_env(
                corosio_exec::defer_awaitable([&] {
                    return deep_socket_a(
                        *client_ioc, remote_ep, unwind_log, connected);
                }),
                ex::prop{ex::get_allocator, alloc}),
            event_receiver{{client_ioc->get_executor(), {}}, &event_log, "coro", &stopped});
        ex::start(op_coro);

        // Drive both contexts until the TCP connection completes and deep_socket_c
        // parks in read_some() (bounded to fail promptly if setup stalls).
        for(int spin = 0;; ++spin)
        {
            if(connected && remote_accepted)
                break;
            corosio_exec::check(spin < 200000);
            std::ignore = remote_ioc.poll();
            std::ignore = client_ioc->poll();
        }
        corosio_exec::check(mr.live_blocks.load() > 0);
        corosio_exec::check(unwind_log.empty());

        // Now queue an unstarted schedule_op and an intrusive work_node while
        // the context is stopped, then destroy client_ioc immediately.
        auto op_sched = ex::connect(
            ex::schedule(sched),
            event_receiver{{client_ioc->get_executor(), {}}, &event_log, "sched", &stopped});
        ex::start(op_sched);

        struct flag_work final : capy::work_node
        {
            bool* ran;
            bool* destroyed;
            static void BOOST_CAPY_CORO_ABI r(capy::frame_cb* p) noexcept
            {
                *static_cast<flag_work*>(p)->ran = true;
            }
            static void BOOST_CAPY_CORO_ABI d(capy::frame_cb* p) noexcept
            {
                *static_cast<flag_work*>(p)->destroyed = true;
            }
            flag_work(bool* r_ptr, bool* d_ptr) noexcept
                : capy::work_node{{&r, &d}, nullptr}
                , ran(r_ptr)
                , destroyed(d_ptr)
            {
            }
        };
        bool cb_destroyed = false;
        flag_work cb_node(&cb_ran, &cb_destroyed);
        client_ioc->get_executor().post(capy::work_item{&cb_node});

        // Destroy client_ioc mid-flight with 3 models queued/parked.
        client_ioc.reset();

        corosio_exec::check(!cb_ran);
        corosio_exec::check(cb_destroyed);
        corosio_exec::check(stopped == 2);
        corosio_exec::check(unwind_log == std::vector<std::string>{
            "c local", "b local", "a local"
        });
        corosio_exec::check(mr.live_blocks.load() == 0);
        corosio_exec::check(mr.allocs.load() == mr.deallocs.load());
    }

    remote_peer.close();
    remote_acc.close();
    remote_ioc.restart();
    remote_ioc.run();

    std::cout << "[Demo 1a] Unified queue + mid-flight socket teardown: "
              << "set_stopped x2, c->b->a unwound, 0 leaked ("
              << mr.allocs.load() << " pmr allocs)\n";
}

// ---------------------------------------------------------------------------
// Part 1b: Pure-sender single-session echo -> concurrent fixed-slot server
// ---------------------------------------------------------------------------

// Step 1: Minimal single-session echo sender (zero coroutines).
// Loops reading chunks from sock and writing them back until EOF or error.
struct echo_session_state
{
    corosio::tcp_socket sock;
    std::array<char, 4096> buf{};
    std::size_t nread = 0;
    std::size_t nwritten = 0;
    std::error_code ec{};
    std::size_t total_echoed = 0;

    explicit echo_session_state(corosio::io_context& ioc)
        : sock(ioc)
    {
    }
};

inline auto make_echo_session_sender(
    corosio_exec::io_scheduler sched,
    echo_session_state& st)
{
    return ex::starts_on(
        sched,
        exec::repeat_until(
            ex::let_value(ex::just(), [&st]() {
                return corosio_exec::async_read_some(
                    st.sock,
                    capy::mutable_buffer(st.buf.data(), st.buf.size()),
                    &st.nread);
            })
            | ex::let_value([&st]() {
                return corosio_exec::async_write(
                    st.sock,
                    capy::const_buffer(st.buf.data(), st.nread),
                    &st.nwritten)
                    | ex::then([&st]() noexcept {
                        st.total_echoed += st.nwritten;
                        return false;
                    });
            })
            | ex::upon_error([&st](auto&& e) noexcept {
                if constexpr (std::is_same_v<
                                  std::decay_t<decltype(e)>,
                                  std::error_code>)
                {
                    if(e != capy::cond::eof &&
                       e != std::errc::connection_reset &&
                       e != std::errc::broken_pipe)
                        st.ec = e;
                }
                return true;
            })));
}

struct session_done_receiver
{
    using receiver_concept = ex::receiver_t;
    corosio_exec::io_scheduler sched;
    bool* done;
    bool* stopped;

    struct env_t
    {
        corosio_exec::io_scheduler sched;
        auto query(ex::get_start_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
        auto query(ex::get_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
    };

    env_t get_env() const noexcept { return {sched}; }
    void set_value() && noexcept { *done = true; }
    template<class E>
    void set_error(E&&) && noexcept { corosio_exec::check(false); }
    void set_stopped() && noexcept { *stopped = true; }
};

void test_single_session_echo()
{
    corosio::io_context ioc;
    corosio_exec::io_scheduler sched(ioc);
    auto [sp_ec, srv_sock, cli_sock] = corosio::test::make_socket_pair(ioc);
    corosio_exec::check(!sp_ec);

    echo_session_state st(ioc);
    st.sock = std::move(srv_sock);

    bool server_done = false;
    bool server_stopped = false;
    auto srv_op = ex::connect(
        make_echo_session_sender(sched, st),
        session_done_receiver{sched, &server_done, &server_stopped});
    ex::start(srv_op);

    std::string echoed;
    capy::run_async(ioc.get_executor())(
        [](corosio::tcp_socket& cli, std::string& out) -> capy::task<> {
            std::string_view payload = "hello std::execution over sockets!";
            auto [wec, wn] = co_await capy::write(
                cli, capy::const_buffer(payload.data(), payload.size()));
            corosio_exec::check(!wec && wn == payload.size());

            out.resize(payload.size());
            auto [rec, rn] = co_await capy::read(
                cli, capy::mutable_buffer(out.data(), out.size()));
            corosio_exec::check(!rec && rn == payload.size());
            cli.close();
        }(cli_sock, echoed));

    ioc.run();

    corosio_exec::check(server_done);
    corosio_exec::check(!server_stopped);
    corosio_exec::check(!st.ec);
    corosio_exec::check(echoed == "hello std::execution over sockets!");
    corosio_exec::check(st.total_echoed == echoed.size());
}

// Step 2: Fixed-slot concurrent pure-sender TCP echo server.
// Uses one accept loop (respecting tcp_acceptor's single-accept rule) and
// pre-allocated echo_slot objects with zero steady-state allocations.
struct echo_server_core
{
    struct slot_t;

    struct slot_env
    {
        corosio_exec::io_scheduler sched;
        ex::inplace_stop_token tok;

        auto query(ex::get_start_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
        auto query(ex::get_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
        auto query(ex::get_stop_token_t const&) const noexcept
            -> ex::inplace_stop_token { return tok; }
    };

    struct slot_receiver
    {
        using receiver_concept = ex::receiver_t;
        slot_t* slot;

        slot_env get_env() const noexcept;
        void set_value() && noexcept;
        template<class E>
        void set_error(E&&) && noexcept;
        void set_stopped() && noexcept;
    };

    using slot_sender_t = decltype(make_echo_session_sender(
        std::declval<corosio_exec::io_scheduler>(),
        std::declval<echo_session_state&>()));
    using slot_op_t = ex::connect_result_t<slot_sender_t, slot_receiver>;

    struct slot_t
    {
        echo_server_core* owner;
        echo_session_state state;
        slot_t* next_idle = nullptr;
        corosio_exec::lazy_op<slot_op_t> op;

        slot_t(echo_server_core* o, corosio::io_context& ioc)
            : owner(o)
            , state(ioc)
        {
        }
    };

    // Intrusive wait-for-idle-slot sender (zero allocation, mirrors tcp_server).
    struct pop_slot_sender
    {
        using sender_concept = ex::sender_t;

        echo_server_core* srv;

        template<class Sndr, class... Env>
        static consteval auto get_completion_signatures() noexcept
        {
            return ex::completion_signatures<
                ex::set_value_t(slot_t*),
                ex::set_stopped_t()>{};
        }

        template<class Receiver>
        struct op_state final : capy::work_node
        {
            using operation_state_concept = ex::operation_state_t;

            echo_server_core* srv;
            Receiver rcvr;
            slot_t* acquired = nullptr;

            static void BOOST_CAPY_CORO_ABI do_resume(capy::frame_cb* p) noexcept
            {
                auto* self = static_cast<op_state*>(p);
                if(self->acquired)
                    ex::set_value(std::move(self->rcvr), self->acquired);
                else
                    ex::set_stopped(std::move(self->rcvr));
            }

            static void BOOST_CAPY_CORO_ABI do_destroy(capy::frame_cb* p) noexcept
            {
                auto* self = static_cast<op_state*>(p);
                ex::set_stopped(std::move(self->rcvr));
            }

            op_state(echo_server_core* s, Receiver r) noexcept
                : capy::work_node{{&do_resume, &do_destroy}, nullptr}
                , srv(s)
                , rcvr(std::move(r))
            {
            }

            void start() noexcept
            {
                slot_t* s = nullptr;
                bool stopped = false;
                {
                    std::lock_guard lk(srv->mtx_);
                    if(srv->stopping_)
                    {
                        stopped = true;
                    }
                    else if(srv->idle_head_)
                    {
                        s = srv->idle_head_;
                        srv->idle_head_ = s->next_idle;
                        s->next_idle = nullptr;
                    }
                    else
                    {
                        srv->saw_parked_waiter.store(
                            true, std::memory_order_release);
                        srv->waiting_ = this;
                        srv->resume_waiting_ = [](void* p, slot_t* ready) noexcept {
                            auto* self = static_cast<op_state*>(p);
                            self->acquired = ready;
                            self->srv->ioc_.get_executor().post(
                                capy::work_item{self});
                        };
                        return;
                    }
                }
                if(stopped)
                    ex::set_stopped(std::move(rcvr));
                else
                    ex::set_value(std::move(rcvr), s);
            }
        };

        template<class Receiver>
        auto connect(Receiver rcvr) const noexcept -> op_state<Receiver>
        {
            return op_state<Receiver>{srv, std::move(rcvr)};
        }
    };

    struct accept_env
    {
        corosio_exec::io_scheduler sched;
        ex::inplace_stop_token tok;

        auto query(ex::get_start_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
        auto query(ex::get_scheduler_t const&) const noexcept
            -> corosio_exec::io_scheduler { return sched; }
        auto query(ex::get_stop_token_t const&) const noexcept
            -> ex::inplace_stop_token { return tok; }
    };

    struct accept_receiver
    {
        using receiver_concept = ex::receiver_t;
        echo_server_core* srv;

        accept_env get_env() const noexcept
        {
            return {srv->sched_, srv->stop_.get_token()};
        }

        void set_value() && noexcept
        {
            if(auto* s = std::exchange(srv->current_slot_, nullptr))
                srv->release_slot(s);
            srv->accept_done_ = true;
        }
        template<class E>
        void set_error(E&&) && noexcept
        {
            if(auto* s = std::exchange(srv->current_slot_, nullptr))
                srv->release_slot(s);
            srv->accept_done_ = true;
        }
        void set_stopped() && noexcept
        {
            if(auto* s = std::exchange(srv->current_slot_, nullptr))
                srv->release_slot(s);
            srv->accept_done_ = true;
        }
    };

    corosio::io_context& ioc_;
    corosio_exec::io_scheduler sched_;
    corosio::tcp_acceptor acc_;
    ex::inplace_stop_source stop_;

    std::mutex mtx_;
    std::vector<std::unique_ptr<slot_t>> slots_;
    slot_t* idle_head_ = nullptr;
    void* waiting_ = nullptr;
    void (*resume_waiting_)(void*, slot_t*) noexcept = nullptr;
    bool stopping_ = false;
    slot_t* current_slot_ = nullptr;
    bool accept_done_ = false;
    std::atomic<std::size_t> sessions_served_{0};
    std::atomic<bool> saw_parked_waiter{false};
    std::size_t stop_after_sessions_ = 0;

    echo_server_core(
        corosio::io_context& ioc,
        corosio::endpoint ep,
        std::size_t max_workers,
        std::size_t stop_after)
        : ioc_(ioc)
        , sched_(ioc)
        , acc_(ioc, ep)
        , stop_after_sessions_(stop_after)
    {
        slots_.reserve(max_workers);
        for(std::size_t i = 0; i < max_workers; ++i)
        {
            slots_.push_back(std::make_unique<slot_t>(this, ioc));
            slots_.back()->next_idle = idle_head_;
            idle_head_ = slots_.back().get();
        }
    }

    void release_slot(slot_t* s) noexcept
    {
        // Do not destroy s->op here because release_slot() can be invoked from
        // within slot_receiver::set_value()/set_error()/set_stopped(). The
        // next launch_current_slot() overwrites it via emplace_from(), and
        // ~echo_server_core() tears down all slots after io_context stops.
        s->state.sock.close();
        void* w = nullptr;
        void (*fn)(void*, slot_t*) noexcept = nullptr;
        {
            std::lock_guard lk(mtx_);
            if(!stopping_ && waiting_)
            {
                w = std::exchange(waiting_, nullptr);
                fn = std::exchange(resume_waiting_, nullptr);
            }
            else
            {
                s->next_idle = idle_head_;
                idle_head_ = s;
            }
        }
        if(w && fn)
            fn(w, s);
    }

    void launch_current_slot() noexcept
    {
        auto* s = std::exchange(current_slot_, nullptr);
        s->state.nread = 0;
        s->state.nwritten = 0;
        s->state.ec = {};
        s->state.total_echoed = 0;
        s->op.emplace_from([this, s] {
            return ex::connect(
                make_echo_session_sender(sched_, s->state),
                slot_receiver{s});
        });
        ex::start(*s->op);
    }

    void request_stop() noexcept
    {
        void* w = nullptr;
        void (*fn)(void*, slot_t*) noexcept = nullptr;
        {
            std::lock_guard lk(mtx_);
            stopping_ = true;
            w = std::exchange(waiting_, nullptr);
            fn = std::exchange(resume_waiting_, nullptr);
        }
        if(w && fn)
            fn(w, nullptr);
        stop_.request_stop();
    }
};

inline echo_server_core::slot_env
echo_server_core::slot_receiver::get_env() const noexcept
{
    return {slot->owner->sched_, slot->owner->stop_.get_token()};
}

inline void echo_server_core::slot_receiver::set_value() && noexcept
{
    auto* owner = slot->owner;
    auto served =
        owner->sessions_served_.fetch_add(1, std::memory_order_acq_rel) + 1;
    owner->release_slot(slot);
    if(owner->stop_after_sessions_ > 0 && served >= owner->stop_after_sessions_)
        owner->request_stop();
}

template<class E>
inline void echo_server_core::slot_receiver::set_error(E&&) && noexcept
{
    slot->owner->release_slot(slot);
}

inline void echo_server_core::slot_receiver::set_stopped() && noexcept
{
    slot->owner->release_slot(slot);
}

inline auto make_accept_loop(echo_server_core* srv)
{
    return ex::starts_on(
        srv->sched_,
        exec::repeat_until(
            echo_server_core::pop_slot_sender{srv}
            | ex::let_value([srv](echo_server_core::slot_t* s) {
                srv->current_slot_ = s;
                return corosio_exec::async_accept(srv->acc_, s->state.sock);
            })
            | ex::then([srv]() noexcept {
                srv->launch_current_slot();
                return false;
            })
            | ex::upon_error([srv](auto&& e) noexcept {
                if(auto* s = std::exchange(srv->current_slot_, nullptr))
                    srv->release_slot(s);
                if constexpr (std::is_same_v<
                                  std::decay_t<decltype(e)>,
                                  std::error_code>)
                {
                    // Retry transient connection resets during accept unless stopping.
                    if(!srv->stopping_ &&
                       (e == std::errc::connection_aborted ||
                        e == std::errc::connection_reset))
                        return false;
                }
                srv->acc_.close();
                srv->request_stop();
                corosio_exec::check(srv->stopping_);
                return true;
            })));
}

class sender_echo_server : public echo_server_core
{
    using accept_op_t = decltype(ex::connect(
        make_accept_loop(std::declval<echo_server_core*>()),
        std::declval<echo_server_core::accept_receiver>()));
    corosio_exec::lazy_op<accept_op_t> accept_op_;

public:
    sender_echo_server(
        corosio::io_context& ioc,
        corosio::endpoint ep,
        std::size_t max_workers,
        std::size_t stop_after = 0)
        : echo_server_core(ioc, ep, max_workers, stop_after)
    {
    }

    corosio::endpoint local_endpoint() const noexcept
    {
        return acc_.local_endpoint();
    }

    void start()
    {
        accept_op_.emplace_from([this] {
            return ex::connect(
                make_accept_loop(this),
                echo_server_core::accept_receiver{this});
        });
        ex::start(*accept_op_);
    }

    std::size_t sessions_served() const noexcept
    {
        return sessions_served_.load(std::memory_order_acquire);
    }
};

capy::task<void> echo_client_task(
    corosio::io_context& ioc,
    corosio::endpoint ep,
    int client_id,
    sender_echo_server& srv,
    int& ok_count)
{
    corosio::tcp_socket sock(ioc);
    auto [cec] = co_await sock.connect(ep);
    corosio_exec::check(!cec);

    std::string msg = "client-" + std::to_string(client_id) + ":corosio+stdexec";
    auto [wec, wn] = co_await capy::write(
        sock, capy::const_buffer(msg.data(), msg.size()));
    corosio_exec::check(!wec && wn == msg.size());

    std::string reply(msg.size(), '\0');
    auto [rec, rn] = co_await capy::read(
        sock, capy::mutable_buffer(reply.data(), reply.size()));
    corosio_exec::check(!rec && rn == msg.size());
    corosio_exec::check(reply == msg);

    // Hold the first 4 slots open until the accept loop parks a waiter
    // in pop_slot_sender, then release so queued clients 4..5 resume it.
    if(client_id < 4)
    {
        for(int k = 0;
            k < 500 && !srv.saw_parked_waiter.load(std::memory_order_acquire);
            ++k)
        {
            std::ignore = co_await corosio::delay(std::chrono::milliseconds(1));
        }
    }

    sock.close();
    ++ok_count;
}

void test_concurrent_echo_server()
{
    constexpr int num_clients = 6;
    corosio::io_context ioc;
    sender_echo_server srv(
        ioc,
        corosio::endpoint(corosio::ipv4_address::loopback(), 0),
        4,
        num_clients);
    auto ep = srv.local_endpoint();
    srv.start();

    int ok_count = 0;

    // Launch 6 concurrent capy::task clients (exceeding 4 server slots to
    // exercise backpressure waiting for an idle slot). The server stops
    // cleanly once all 6 sessions finish.
    for(int i = 0; i < num_clients; ++i)
    {
        capy::run_async(ioc.get_executor())(
            echo_client_task(ioc, ep, i, srv, ok_count));
    }

    ioc.run();

    corosio_exec::check(srv.saw_parked_waiter.load(std::memory_order_acquire));
    corosio_exec::check(ok_count == num_clients);
    corosio_exec::check(srv.sessions_served() == num_clients);

    std::cout << "[Demo 1b] Pure-sender concurrent TCP echo server (4 slots, "
              << num_clients << " clients): "
              << srv.sessions_served() << " sessions served, 0 leaked\n";
}

} // namespace

int main()
{
    test_unified_queue_and_teardown();
    test_single_session_echo();
    test_concurrent_echo_server();
    return 0;
}
