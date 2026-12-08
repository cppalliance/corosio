# `std::execution` Interoperability Examples for Corosio

This directory shows how `std::execution` (tested against `NVIDIA/stdexec`) and Boost.Corosio + Boost.Capy work together over real operating-system sockets without asking either ecosystem to rewrite the other.

`std::execution` brings compile-time sender graphs (`when_all`, `continues_on`, `bulk`, `counting_scope`). Capy and Corosio bring production IOCP, `epoll`, `kqueue`, and `io_uring` sockets, DNS resolution, timers, `capy::work_node` scheduling, `root_work_base` cancellation/teardown, and `boost::capy::task`.

## Design highlights

- **Shared work queue:** `corosio_exec::io_scheduler::schedule()` derives from `capy::work_node`, sharing the same `io_context` queue with callbacks and coroutines with zero heap allocations.
- **No `std::execution::task`:** Every coroutine task in this suite is `boost::capy::task`. Pure-sender pipelines use zero coroutine frames.
- **Both directions supported:** Pure `stdexec` pipelines drive Corosio `io_context`, `tcp_acceptor`, `tcp_socket`, `resolver`, `delay`, and `timeout` directly; `corosio::tcp_server` workers and `capy::task` sessions consume parallel `stdexec` graphs via `corosio_exec::await_sender`.
- **Lossless `(error_code, byte_count)` handling:** `as_sender` rejects compound `(error_code, ...)` awaitables at compile time so partial bytes on `eof` or `connection_reset` are never dropped; callers choose `async_read_some(..., &n)`, `as_results_sender(...)`, or `capy::task<std::error_code>`.
- **Member customization points:** Senders and environments use C++26 member `get_completion_signatures`, `connect`, `start`, and `query` rather than ADL tag-invoke overloads.

## Demos included

| Target | Source & guide | Focus |
|---|---|---|
| `corosio_example_exec_smoke` | `demo_0_smoke.cpp` | Build gate check across `io_context`, `capy::task`, `bulk`, `when_all`, `repeat_until`, `counting_scope`, and `get_allocator` |
| `corosio_example_exec_demo_1` | [demo_1_work_queue_and_echo_server.md](demo_1_work_queue_and_echo_server.md) | Unified `work_node` queue, abrupt `~io_context()` teardown, single-session to concurrent fixed-slot pure-sender TCP echo server |
| `corosio_example_exec_demo_2` | [demo_2_http_client.md](demo_2_http_client.md) | Pure-sender HTTP/1.1 client (`http://boost.org/` default, CLI URL override, `--self-test` loopback), `timeout`, and 4-way `(ec, n)` comparison |
| `corosio_example_exec_demo_3` | [demo_3_when_all_and_compute_offload.md](demo_3_when_all_and_compute_offload.md) | `when_all` fan-out and sibling cancellation, zero-copy `continues_on` + `bulk(par)`, and `tcp_server` calling `await_sender` |
| `corosio_example_exec_demo_4` | [demo_4_allocators_and_telemetry.md](demo_4_allocators_and_telemetry.md) | Stack-PMR `exec::get_frame_allocator` / `get_allocator` propagation, `exec::function` vs `exec::any_sender` audit, foreign `sync_wait`, and pre-filled fast-path benchmark |
| `corosio_example_exec_demo_5` | [demo_5_counting_scope.md](demo_5_counting_scope.md) | Dynamic concurrency with `stdexec::counting_scope` and `root_work_base`-powered `counting_scope` over live sockets |

## Building and running

Requirements for building the opt-in execution examples (default C++20 library builds do not require these):

- CMake 3.25.0 or newer when fetching `stdexec` automatically (or an installed `stdexec` >= 0.11.0 providing `stdexec::spawn` and `stdexec::counting_scope`)
- Boost.Capy available either as a sibling `../capy` checkout or through a parent Boost superproject supplying `Boost::capy`
- A C++23 compiler (verified with MSVC 19.51, GCC 16.2, and Clang 22.1)

Configure with C++23 enabled and `BOOST_COROSIO_BUILD_EXECUTION_EXAMPLES=ON` (default `OFF` so regular C++20 Corosio builds do not require `stdexec`):

```sh
cmake -B build-exec -DCMAKE_BUILD_TYPE=Release -DBOOST_COROSIO_BUILD_EXAMPLES=ON -DBOOST_COROSIO_BUILD_EXECUTION_EXAMPLES=ON
cmake --build build-exec --target corosio_example_exec_smoke corosio_example_exec_demo_1 corosio_example_exec_demo_2 corosio_example_exec_demo_3 corosio_example_exec_demo_4 corosio_example_exec_demo_5
ctest --test-dir build-exec -R corosio_example_exec_ --output-on-failure
```

To fetch live HTTP replies with Demo 2 instead of running only the offline loopback suite:

```sh
./build-exec/example/execution/corosio_example_exec_demo_2
./build-exec/example/execution/corosio_example_exec_demo_2 http://example.com/
```
