//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Demo 3: stdexec::when_all Fan-Out and Bidirectional Compute Offload
//
// Part 3a: Pure-sender stdexec::when_all scatter-gather across 4 concurrent
//          loopback TCP requests (zero shared_ptrs), plus sibling cancellation
//          where a 40ms timeout cancels a sibling parked on tcp_socket::read_some.
// Part 3b: Direction A - Pure-sender server reads batched data on io_scheduler,
//          slices zero-copy spans, hops to exec::static_thread_pool via
//          continues_on + bulk(par), returns via continues_on(io_sched), and
//          keeps std::error_code I/O failures separate from exception_ptr faults.
// Part 3c: Direction B - corosio::tcp_server + capy::task consumes a parallel
//          stdexec::bulk graph via await_sender and catches offloaded exceptions.

#include "corosio_exec.hpp"

#include <boost/corosio/tcp_server.hpp>
#include <boost/capy/ex/run_async.hpp>
#include <boost/capy/ex/work_guard.hpp>
#include <boost/capy/io/read.hpp>
#include <boost/capy/io/write.hpp>
#include <boost/capy/task.hpp>

#include <exec/static_thread_pool.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;
using namespace std::chrono_literals;

namespace {

constexpr std::size_t block_size = 1024;
constexpr int num_blocks = 4;
constexpr std::size_t batch_bytes = block_size * num_blocks;

std::uint64_t
compute_fnv1a(char const* data, std::size_t len) noexcept
{
    constexpr std::uint64_t basis = 14695981039346656037ULL;
    constexpr std::uint64_t prime = 109951628211ULL;

    std::uint64_t h = basis;
    for(std::size_t i = 0; i < len; ++i)
    {
        h ^= static_cast<unsigned char>(data[i]);
        h *= prime;
    }
    return h;
}

std::string
to_hex(std::uint64_t v)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string s(16, '0');
    for(int i = 15; i >= 0; --i)
    {
        s[static_cast<std::size_t>(i)] = digits[v & 0xf];
        v >>= 4;
    }
    return s;
}

std::string
format_digests(std::array<std::uint64_t, num_blocks> const& hashes)
{
    std::string out;
    out.reserve(num_blocks * 17);
    for(auto h : hashes)
    {
        out += to_hex(h);
        out.push_back('\n');
    }
    return out;
}

std::string
make_test_payload(char seed)
{
    std::string payload(batch_bytes, '\0');
    for(std::size_t i = 0; i < batch_bytes; ++i)
        payload[i] = static_cast<char>(seed + static_cast<char>(i % 29));
    return payload;
}

std::string
expected_batch_reply(std::string_view payload)
{
    std::array<std::uint64_t, num_blocks> expected{};
    for(int b = 0; b < num_blocks; ++b)
    {
        expected[static_cast<std::size_t>(b)] = compute_fnv1a(
            payload.data() + static_cast<std::size_t>(b) * block_size,
            block_size);
    }
    return format_digests(expected);
}

// ---------------------------------------------------------------------------
// Part 3a: Pure-sender when_all scatter-gather and sibling cancellation
// ---------------------------------------------------------------------------

class echo_ping_worker final : public corosio::tcp_server::worker_base
{
    corosio::io_context& ioc_;
    corosio::tcp_socket sock_;

public:
    explicit echo_ping_worker(corosio::io_context& ioc)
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

        if(req.starts_with("ping-"))
        {
            std::string reply = "pong-" + req.substr(5);
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(reply.data(), reply.size()));
        }
        sock_.close();
    }
};

struct req_state
{
    corosio::tcp_socket sock;
    std::string req;
    std::array<char, 64> buf{};
    std::size_t nread = 0;
    std::string reply;
    std::error_code read_ec{};

    req_state(corosio::io_context& ioc, int id)
        : sock(ioc)
        , req("ping-" + std::to_string(id) + "\n")
    {
    }
};

auto make_ping_sender(corosio::endpoint ep, req_state& st)
{
    return corosio_exec::async_connect(st.sock, ep)
        | ex::let_value([&st]() {
            return corosio_exec::async_write(
                st.sock, capy::const_buffer(st.req.data(), st.req.size()));
        })
        | ex::let_value([&st]() {
            return exec::repeat_until(
                ex::let_value(ex::just(), [&st]() {
                    return corosio_exec::async_read_some(
                        st.sock,
                        capy::mutable_buffer(st.buf.data(), st.buf.size()),
                        &st.nread);
                })
                | ex::then([&st]() noexcept {
                    st.reply.append(st.buf.data(), st.nread);
                    st.nread = 0;
                    return st.reply.find('\n') != std::string::npos;
                })
                | ex::upon_error([&st](auto&& e) noexcept {
                    if(st.nread > 0)
                    {
                        st.reply.append(st.buf.data(), st.nread);
                        st.nread = 0;
                    }
                    if constexpr (std::is_same_v<
                                      std::decay_t<decltype(e)>,
                                      std::error_code>)
                    {
                        if(e != capy::cond::eof)
                            st.read_ec = e;
                    }
                    return true;
                }));
        })
        | ex::let_value([&st]() {
            return corosio_exec::split_ec(
                ex::just()
                | ex::then([&st]() noexcept -> std::error_code {
                    return st.read_ec;
                }));
        })
        | ex::then([&st]() noexcept {
            st.sock.close();
            return st.reply;
        });
}

void test_when_all_scatter_and_sibling_cancel()
{
    // 3a-1: 4 concurrent requests combined with stdexec::when_all (zero shared_ptr)
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<echo_ping_worker>> workers;
        for(int i = 0; i < 4; ++i)
            workers.push_back(std::make_unique<echo_ping_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        std::array<req_state, 4> reqs{
            req_state(ioc, 0),
            req_state(ioc, 1),
            req_state(ioc, 2),
            req_state(ioc, 3)};

        std::array<std::string, 4> replies;
        corosio_exec::sender_outcome out;

        auto op = ex::connect(
            ex::starts_on(
                corosio_exec::io_scheduler{ioc},
                ex::when_all(
                    make_ping_sender(ep, reqs[0]),
                    make_ping_sender(ep, reqs[1]),
                    make_ping_sender(ep, reqs[2]),
                    make_ping_sender(ep, reqs[3]))
                | ex::then([&](
                               std::string r0,
                               std::string r1,
                               std::string r2,
                               std::string r3) noexcept {
                    replies[0] = std::move(r0);
                    replies[1] = std::move(r1);
                    replies[2] = std::move(r2);
                    replies[3] = std::move(r3);
                })),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc},
                &out,
                [&]() noexcept { srv.stop(); }));

        ex::start(op);
        ioc.run();
        srv.join();

        corosio_exec::check(out.succeeded);
        corosio_exec::check(!out.has_error());
        for(int i = 0; i < 4; ++i)
        {
            corosio_exec::check(
                replies[static_cast<std::size_t>(i)] ==
                "pong-" + std::to_string(i) + "\n");
        }
    }

    // 3a-2: Sibling timeout inside when_all cancels live sibling tcp_socket read
    {
        corosio::io_context ioc;
        corosio::tcp_server srv(ioc, ioc.get_executor());
        corosio_exec::check(!srv.bind(
            corosio::endpoint(corosio::ipv4_address::loopback(), 0)));
        std::vector<std::unique_ptr<echo_ping_worker>> workers;
        for(int i = 0; i < 2; ++i)
            workers.push_back(std::make_unique<echo_ping_worker>(ioc));
        srv.set_workers(std::move(workers));
        srv.start();

        auto ep = srv.local_endpoint();
        corosio::tcp_socket s0(ioc);
        corosio::tcp_socket s1(ioc);
        std::string hold_msg = "hold\n";
        std::array<char, 32> b0{};
        std::array<char, 32> b1{};
        std::size_t n0 = 0;
        std::size_t n1 = 0;
        std::atomic<bool> branch0_entered_read{false};
        std::atomic<bool> branch0_stopped{false};

        auto branch_slow =
            corosio_exec::async_connect(s0, ep)
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    s0, capy::const_buffer(hold_msg.data(), hold_msg.size()));
            })
            | ex::let_value([&]() {
                branch0_entered_read.store(true, std::memory_order_release);
                return corosio_exec::async_read_some(
                    s0, capy::mutable_buffer(b0.data(), b0.size()), &n0);
            })
            | ex::let_stopped([&]() noexcept {
                branch0_stopped.store(true, std::memory_order_release);
                return ex::just_stopped();
            });

        auto branch_timeout =
            corosio_exec::async_connect(s1, ep)
            | ex::let_value([&]() {
                return corosio_exec::async_write(
                    s1, capy::const_buffer(hold_msg.data(), hold_msg.size()));
            })
            | ex::let_value([&]() {
                return corosio_exec::async_read_some_for(
                    s1, capy::mutable_buffer(b1.data(), b1.size()), &n1, 40ms);
            });

        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::starts_on(
                corosio_exec::io_scheduler{ioc},
                ex::when_all(
                    std::move(branch_slow),
                    std::move(branch_timeout))),
            corosio_exec::make_outcome_receiver(
                corosio_exec::io_scheduler{ioc},
                &out,
                [&]() noexcept {
                    s0.close();
                    s1.close();
                    srv.stop();
                }));

        ex::start(op);
        ioc.run();
        srv.join();

        corosio_exec::check(!out.succeeded);
        corosio_exec::check(!out.stopped);
        corosio_exec::check(out.ec == capy::cond::timeout);
        corosio_exec::check(branch0_entered_read.load(std::memory_order_acquire));
        corosio_exec::check(branch0_stopped.load(std::memory_order_acquire));
    }

    std::cout << "[Demo 3a] when_all 4-way fan-out + sibling cancellation verified\n";
}

// ---------------------------------------------------------------------------
// Part 3b: Direction A - Pure-sender zero-copy continues_on + bulk offload
// ---------------------------------------------------------------------------

void test_pure_sender_continues_on_and_bulk()
{
    exec::static_thread_pool compute_pool(4);

    // 3b-1: Pure-sender server reads 4KB, zero-copy slices in place,
    // hashes across 4 slices in bulk(par) on compute_pool, returns via
    // continues_on(io_sched), and sends digests back.
    {
        corosio::io_context ioc;
        corosio_exec::io_scheduler io_sched(ioc);
        corosio::tcp_acceptor acc(
            ioc, corosio::endpoint(corosio::ipv4_address::loopback(), 0));
        auto ep = acc.local_endpoint();

        struct offload_session
        {
            corosio::io_context& ioc;
            corosio::tcp_socket sock;
            std::array<char, batch_bytes> rx_buf{};
            std::size_t received = 0;
            std::size_t chunk_read = 0;
            std::error_code read_ec{};
            std::array<std::span<char const>, num_blocks> slices{};
            std::array<std::uint64_t, num_blocks> digests{};
            std::array<std::thread::id, num_blocks> worker_tids{};
            std::string tx_buf;
            std::thread::id io_read_tid{};
            std::thread::id io_write_tid{};
            std::optional<capy::work_guard<corosio::io_context::executor_type>> wg;

            explicit offload_session(corosio::io_context& ctx)
                : ioc(ctx)
                , sock(ctx)
            {
            }
        };

        offload_session srv_st(ioc);
        corosio_exec::sender_outcome srv_out;

        auto srv_sender =
            corosio_exec::async_accept(acc, srv_st.sock)
            | ex::let_value([&srv_st]() {
                return exec::repeat_until(
                    ex::let_value(ex::just(), [&srv_st]() {
                        return corosio_exec::async_read_some(
                            srv_st.sock,
                            capy::mutable_buffer(
                                srv_st.rx_buf.data() + srv_st.received,
                                srv_st.rx_buf.size() - srv_st.received),
                            &srv_st.chunk_read);
                    })
                    | ex::then([&srv_st]() noexcept {
                        srv_st.received += srv_st.chunk_read;
                        srv_st.chunk_read = 0;
                        return srv_st.received >= batch_bytes;
                    })
                    | ex::upon_error([&srv_st](auto&& e) noexcept {
                        srv_st.received += srv_st.chunk_read;
                        srv_st.chunk_read = 0;
                        if constexpr (std::is_same_v<
                                          std::decay_t<decltype(e)>,
                                          std::error_code>)
                            srv_st.read_ec = e;
                        return true;
                    }));
            })
            | ex::let_value([&srv_st]() {
                return corosio_exec::split_ec(
                    ex::just()
                    | ex::then([&srv_st]() noexcept -> std::error_code {
                        return srv_st.read_ec;
                    }));
            })
            | ex::then([&srv_st]() noexcept {
                srv_st.io_read_tid = std::this_thread::get_id();
                for(int b = 0; b < num_blocks; ++b)
                {
                    srv_st.slices[static_cast<std::size_t>(b)] =
                        std::span<char const>(
                            srv_st.rx_buf.data() +
                                static_cast<std::size_t>(b) * block_size,
                            block_size);
                }
                // Keep io_context::run() alive across the compute_pool hop.
                srv_st.wg.emplace(srv_st.ioc.get_executor());
            })
            | ex::continues_on(compute_pool.get_scheduler())
            | ex::bulk(ex::par, num_blocks, [&srv_st](int idx) noexcept {
                auto i = static_cast<std::size_t>(idx);
                srv_st.worker_tids[i] = std::this_thread::get_id();
                srv_st.digests[i] = compute_fnv1a(
                    srv_st.slices[i].data(), srv_st.slices[i].size());
            })
            | ex::continues_on(io_sched)
            | ex::let_value([&srv_st]() {
                srv_st.io_write_tid = std::this_thread::get_id();
                srv_st.tx_buf = format_digests(srv_st.digests);
                return corosio_exec::async_write(
                    srv_st.sock,
                    capy::const_buffer(
                        srv_st.tx_buf.data(), srv_st.tx_buf.size()));
            })
            | ex::then([&srv_st]() noexcept {
                srv_st.sock.close();
                srv_st.wg.reset();
            })
            | ex::upon_error([&srv_st](auto&& e) noexcept {
                srv_st.sock.close();
                srv_st.wg.reset();
                if constexpr (std::is_same_v<
                                  std::decay_t<decltype(e)>,
                                  std::error_code>)
                    srv_st.read_ec = e;
            });

        auto srv_op = ex::connect(
            ex::starts_on(io_sched, std::move(srv_sender)),
            corosio_exec::make_outcome_receiver(io_sched, &srv_out));

        std::string payload = make_test_payload('A');
        std::string client_reply;
        std::error_code cli_ec{};

        auto client_task = [&]() -> capy::task<> {
            corosio::tcp_socket sock(ioc);
            auto [cec] = co_await sock.connect(ep);
            corosio_exec::check(!cec);
            auto [wec, wn] = co_await capy::write(
                sock, capy::const_buffer(payload.data(), payload.size()));
            corosio_exec::check(!wec && wn == payload.size());

            client_reply.resize(num_blocks * 17);
            auto [rec, rn] = co_await capy::read(
                sock,
                capy::mutable_buffer(client_reply.data(), client_reply.size()));
            cli_ec = rec;
            corosio_exec::check(!cli_ec && rn == client_reply.size());
            sock.close();
        };

        ex::start(srv_op);
        capy::run_async(ioc.get_executor())(client_task());
        ioc.run();
        acc.close();

        corosio_exec::check(srv_out.succeeded);
        corosio_exec::check(!srv_st.read_ec);
        corosio_exec::check(srv_st.received == batch_bytes);
        corosio_exec::check(srv_st.io_read_tid == srv_st.io_write_tid);
        corosio_exec::check(client_reply == expected_batch_reply(payload));
        for(auto tid : srv_st.worker_tids)
            corosio_exec::check(tid != srv_st.io_read_tid);
    }

    // 3b-2: Compute exception stays std::exception_ptr while I/O errors stay std::error_code
    {
        corosio::io_context ioc;
        corosio_exec::io_scheduler io_sched(ioc);
        std::optional<capy::work_guard<corosio::io_context::executor_type>> wg;
        wg.emplace(ioc.get_executor());

        auto fault_sender =
            ex::continues_on(ex::just(), compute_pool.get_scheduler())
            | ex::then([]() -> int {
                throw std::runtime_error("simulated_compute_fault");
            })
            | ex::continues_on(io_sched)
            | ex::then([&](int) noexcept { wg.reset(); })
            | ex::upon_stopped([&]() noexcept { wg.reset(); });

        // Note: on_done clears wg even when exception_ptr arrives.
        corosio_exec::sender_outcome out;
        auto op = ex::connect(
            ex::starts_on(io_sched, std::move(fault_sender)),
            corosio_exec::make_outcome_receiver(
                io_sched, &out, [&]() noexcept { wg.reset(); }));
        ex::start(op);
        ioc.run();

        corosio_exec::check(!out.succeeded);
        corosio_exec::check(!out.ec);
        corosio_exec::check(static_cast<bool>(out.eptr));
        bool caught = false;
        try
        {
            std::rethrow_exception(out.eptr);
        }
        catch(std::runtime_error const& e)
        {
            caught = std::string_view(e.what()) == "simulated_compute_fault";
        }
        corosio_exec::check(caught);
    }

    std::cout << "[Demo 3b] Pure-sender zero-copy continues_on + bulk(par) verified\n";
}

// ---------------------------------------------------------------------------
// Part 3c: Direction B - corosio::tcp_server + capy::task via await_sender
// ---------------------------------------------------------------------------

class offload_worker final : public corosio::tcp_server::worker_base
{
    corosio::io_context& ioc_;
    exec::static_thread_pool& pool_;
    corosio::tcp_socket sock_;

public:
    offload_worker(corosio::io_context& ioc, exec::static_thread_pool& pool)
        : ioc_(ioc)
        , pool_(pool)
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
        char mode[5]{};
        auto [mec, mn] = co_await capy::read(
            sock_, capy::mutable_buffer(mode, sizeof(mode)));
        if(mec || mn != sizeof(mode))
        {
            sock_.close();
            co_return;
        }

        if(std::string_view(mode, sizeof(mode)) == "FAIL!")
        {
            std::string reply;
            try
            {
                std::ignore = co_await corosio_exec::await_sender(
                    ex::starts_on(pool_.get_scheduler(), ex::just())
                    | ex::then([]() -> int {
                        throw std::runtime_error("await_sender_fault");
                    }));
            }
            catch(std::runtime_error const& e)
            {
                reply = std::string("ERR:") + e.what() + "\n";
            }
            // Verify resumption landed back on io_context thread.
            corosio_exec::check(ioc_.get_executor().running_in_this_thread());
            std::ignore = co_await capy::write(
                sock_, capy::const_buffer(reply.data(), reply.size()));
            sock_.close();
            co_return;
        }

        std::array<char, batch_bytes> payload{};
        auto [rec, rn] = co_await capy::read(
            sock_, capy::mutable_buffer(payload.data(), payload.size()));
        if(rec || rn != payload.size())
        {
            sock_.close();
            co_return;
        }

        auto io_tid = std::this_thread::get_id();
        std::array<std::uint64_t, num_blocks> hashes{};
        std::array<std::thread::id, num_blocks> pool_tids{};

        auto computed = co_await corosio_exec::await_sender(
            ex::starts_on(pool_.get_scheduler(), ex::just())
            | ex::bulk(ex::par, num_blocks, [&](int idx) noexcept {
                auto i = static_cast<std::size_t>(idx);
                pool_tids[i] = std::this_thread::get_id();
                hashes[i] = compute_fnv1a(
                    payload.data() + i * block_size, block_size);
            })
            | ex::then([&]() noexcept { return hashes; }));

        corosio_exec::check(ioc_.get_executor().running_in_this_thread());
        corosio_exec::check(std::this_thread::get_id() == io_tid);
        for(auto tid : pool_tids)
            corosio_exec::check(tid != io_tid);

        std::string reply = format_digests(computed);
        std::ignore = co_await capy::write(
            sock_, capy::const_buffer(reply.data(), reply.size()));
        sock_.close();
    }
};

void test_tcp_server_await_sender_offload()
{
    corosio::io_context ioc;
    exec::static_thread_pool compute_pool(4);
    corosio::tcp_server srv(ioc, ioc.get_executor());
    corosio_exec::check(!srv.bind(
        corosio::endpoint(corosio::ipv4_address::loopback(), 0)));

    std::vector<std::unique_ptr<offload_worker>> workers;
    for(int i = 0; i < 4; ++i)
        workers.push_back(std::make_unique<offload_worker>(ioc, compute_pool));
    srv.set_workers(std::move(workers));
    srv.start();

    auto ep = srv.local_endpoint();
    std::atomic<int> remaining{3};

    auto finish_client = [&]() noexcept {
        if(remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            srv.stop();
    };

    // 2 valid batched hash clients
    std::string p1 = make_test_payload('X');
    std::string p2 = make_test_payload('M');
    std::string r1, r2, r3;

    auto hash_client = [&](
                           std::string const& payload,
                           std::string& out_reply) -> capy::task<> {
        corosio::tcp_socket sock(ioc);
        auto [cec] = co_await sock.connect(ep);
        corosio_exec::check(!cec);
        std::string hdr = "HASH!";
        auto [hec, hn] = co_await capy::write(
            sock, capy::const_buffer(hdr.data(), hdr.size()));
        corosio_exec::check(!hec && hn == hdr.size());
        auto [wec, wn] = co_await capy::write(
            sock, capy::const_buffer(payload.data(), payload.size()));
        corosio_exec::check(!wec && wn == payload.size());

        out_reply.resize(num_blocks * 17);
        auto [rec, rn] = co_await capy::read(
            sock, capy::mutable_buffer(out_reply.data(), out_reply.size()));
        corosio_exec::check(!rec && rn == out_reply.size());
        sock.close();
        finish_client();
    };

    auto fail_client = [&]() -> capy::task<> {
        corosio::tcp_socket sock(ioc);
        auto [cec] = co_await sock.connect(ep);
        corosio_exec::check(!cec);
        std::string hdr = "FAIL!";
        auto [wec, wn] = co_await capy::write(
            sock, capy::const_buffer(hdr.data(), hdr.size()));
        corosio_exec::check(!wec && wn == hdr.size());

        char buf[64]{};
        auto [rec, rn] = co_await sock.read_some(
            capy::mutable_buffer(buf, sizeof(buf)));
        corosio_exec::check(!rec || rec == capy::cond::eof);
        r3.assign(buf, rn);
        sock.close();
        finish_client();
    };

    capy::run_async(ioc.get_executor())(hash_client(p1, r1));
    capy::run_async(ioc.get_executor())(hash_client(p2, r2));
    capy::run_async(ioc.get_executor())(fail_client());

    ioc.run();
    srv.join();

    corosio_exec::check(r1 == expected_batch_reply(p1));
    corosio_exec::check(r2 == expected_batch_reply(p2));
    corosio_exec::check(r3 == "ERR:await_sender_fault\n");

    std::cout << "[Demo 3c] tcp_server + capy::task await_sender offload + exception verified\n";
}

} // namespace

int main()
{
    test_when_all_scatter_and_sibling_cancel();
    test_pure_sender_continues_on_and_bulk();
    test_tcp_server_await_sender_offload();
    return EXIT_SUCCESS;
}
