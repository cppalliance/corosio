# Demo 4: PMR Allocator Propagation, Telemetry, and Fast-Path Comparison

## What this demo runs

This demo measures coroutine sizes, global `::operator new` counts, PMR allocator propagation, foreign scheduler portability, and pre-filled loopback socket throughput side by side.

- **Part 4a:** Propagates a stack-backed `std::pmr::monotonic_buffer_resource` into nested `capy::task` coroutines via `exec::get_frame_allocator` (ahead of `stdexec::get_allocator`) and back out through `await_sender`'s `bridge_env` into `exec::function`, verifies zero global heap allocations under normal completion and balanced PMR block cleanup under abrupt `~io_context()` teardown, and verifies the same generic socket sender runs under `stdexec::sync_wait`.
- **Part 4b:** Audits `sizeof(op_state)` and `scoped_new_audit` counts across `io_scheduler::schedule()`, `async_read_some`, multi-step pipelines, `exec::any_sender`, `exec::function` (both default `std::allocator` and PMR `exec::get_frame_allocator`), foreign `sync_wait` fallback, and warmed `capy::task`.
- **Part 4c:** Pre-fills a connected loopback socket pair and compares steady-state `capy::task` reads against pure `stdexec` `repeat_until` + `async_read_some` and `exec::function` (both per-batch and per-operation boundaries) fed with `exec::get_frame_allocator` backed by `capy::get_recycling_memory_resource()`.

## Why this boundary matters

Performance discussions around coroutines versus senders often rely on speculation instead of measurements. Coroutines can run without global allocations when frames reuse a recycling or stack PMR resource, while inline sender pipelines avoid per-frame allocations until type erasure (`exec::any_sender` or `exec::function`) or foreign scheduler boundaries introduce one. Unlike `exec::any_sender`, `exec::function` defers frame allocation until `connect()` and selects its allocator via `exec::get_frame_allocator`.

Measuring all approaches side by side makes every cost visible. Users can pick `capy::task` for readable loops, pure sender chains for flat inline operation states, or `exec::function` for erased sender boundaries knowing the exact byte layout and allocation behavior on each compiler.

## Step-by-step walkthrough

1. **Inject a stack arena through `exec::get_frame_allocator` / `stdexec::get_allocator` (Part 4a).** `defer_awaitable` enters `start()`, installs `alloc` (`tracking_memory_resource` over an 8 KB stack buffer with `null_memory_resource()` upstream), and constructs `outer_socket_read -> inner_socket_read`. Global `::operator new` sees `0` calls during normal completion; a second teardown check verifies `out.stopped` and balanced PMR block deallocations (`live_blocks == 0`) when `~io_context()` cancels mid-flight, and Part `4a-4` confirms `exec::get_frame_allocator` takes precedence over `stdexec::get_allocator` and propagates bidirectionally through `await_sender`'s `bridge_env` into `exec::function`.
2. **Drive the same socket sender on a foreign scheduler.** `stdexec::sync_wait` uses its internal `run_loop` rather than `io_scheduler`. `awaitable_op_state` adapts via `scheduler_executor`, returning `"foreign-ok"` without detached fire-and-forget wrappers.
3. **Measure sizes and allocation counts (Part 4b).** A global `operator new` hook tracks allocations only inside `scoped_new_audit` windows:
   - `io_scheduler::schedule()`, `async_read_some` over `io_scheduler`, and the full connect/write/read pipeline record `0` `operator new` calls.
   - `exec::any_sender` records `>= 1` allocation when erasing the sender and connecting its operation state beyond the 64-byte small buffer.
   - `exec::function` records `0` allocations at construction and `1` allocation at `connect()` with default `std::allocator`, or `0` global `operator new` calls (`1` PMR frame allocation) when fed `exec::get_frame_allocator`.
   - Foreign `sync_wait` records `>= 1` allocation for `scheduler_executor::holder`.
   - Warmed `capy::task` keeps handle size at `sizeof(void*)` and records `0` global allocations.
4. **Compare pre-filled loopback reads (Part 4c).** Each batch pre-writes `32 x 64` bytes into the socket buffer and drains `6,400` total reads with `capy::task`, pure `stdexec` `repeat_until`, and `exec::function` (both per-batch and per-operation boundaries) fed with `exec::get_frame_allocator` over `capy::get_recycling_memory_resource()`, verifying `0` steady-state global allocations across all loops.

## Tradeoffs and simplifications

- **Foreign scheduler allocation:** Resuming an arbitrary external `std::execution` scheduler inside Capy's `Executor::post(work_item&&)` interface uses one heap-allocated `holder` per transfer because the target scheduler's operation state size is unknown to `work_node`. Native `io_scheduler` skips `holder` and pays zero allocations.
- **Synchronous `operator new` window:** Auditing `scoped_new_audit` outside socket-pair creation isolates per-operation runtime allocations from one-time Winsock/socket handle setup.
- **No `std::execution::task` anywhere:** Coroutine measurements reflect `boost::capy::task` only.

## Checks and measurements

- Part 4a verifies `sizeof(capy::task<capy::results<std::size_t>>) == sizeof(void*)`, `pipe_new_calls == 0`, exact stack-PMR block cleanup (`live_blocks == 0`), `exec::get_frame_allocator` precedence over `stdexec::get_allocator`, `bridge_env` forwarding into `exec::function`, and foreign `sync_wait` data delivery.
- Part 4b prints exact `sizeof(op)` and asserts `new_calls == 0` for `schedule()`, `async_read_some`, the multi-step pipeline, `exec::function` under PMR `exec::get_frame_allocator`, and warmed `capy::task`, alongside `ctor_new == 0` / `connect_new == 1` for default `exec::function` and non-zero counts for `exec::any_sender` and foreign fallback.
- Part 4c verifies `6,400` socket reads complete with `0` global allocations across `capy::task`, pure `stdexec`, `exec::function` (batch), and `exec::function` (per-op), and prints measured `ns/op` on each toolchain.
