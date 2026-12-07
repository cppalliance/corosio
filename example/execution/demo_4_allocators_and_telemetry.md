# Demo 4: PMR Allocator Propagation, Telemetry, and Fast-Path Comparison

## What this demo runs

This demo measures coroutine sizes, global `::operator new` counts, PMR allocator propagation, foreign scheduler portability, and pre-filled loopback socket throughput side by side.

- **Part 4a:** Propagates a stack-backed `std::pmr::monotonic_buffer_resource` into nested `capy::task` coroutines via `stdexec::get_allocator`, verifies zero global heap allocations under normal completion and verifies stopped completion plus PMR block cleanup under abrupt `~io_context()` teardown, and verifies the same generic socket sender runs under `stdexec::sync_wait`.
- **Part 4b:** Audits `sizeof(op_state)` and `scoped_new_audit` counts across `io_scheduler::schedule()`, `async_read_some`, multi-step pipelines, `exec::any_sender`, foreign `sync_wait` fallback, and warmed `capy::task`.
- **Part 4c:** Pre-fills a connected loopback socket pair and compares steady-state `capy::task` reads against pure `stdexec` `repeat_until` + `async_read_some`.

## Why this boundary matters

Performance discussions around coroutines versus senders often rely on speculation instead of measurements. Coroutines can run without global allocations when frames reuse a recycling or stack PMR resource, while sender pipelines avoid per-frame allocations natively until type erasure (`exec::any_sender`) or foreign scheduler boundaries introduce one.

Measuring both side by side makes every cost visible. Users can pick `capy::task` for readable loops or pure sender chains for flat inline operation states knowing the exact byte layout and allocation behavior on each compiler.

## Step-by-step walkthrough

1. **Inject a stack arena through `stdexec::get_allocator` (Part 4a).** `defer_awaitable` enters `start()`, installs `alloc` (`tracking_memory_resource` over an 8 KB stack buffer with `null_memory_resource()` upstream), and constructs `outer_socket_read -> inner_socket_read`. Global `::operator new` sees `0` calls during normal completion; a second teardown check verifies `out.stopped` and balanced PMR block deallocations (`live_blocks == 0`) when `~io_context()` cancels mid-flight.
2. **Drive the same socket sender on a foreign scheduler.** `stdexec::sync_wait` uses its internal `run_loop` rather than `io_scheduler`. `awaitable_op_state` adapts via `scheduler_executor`, returning `"foreign-ok"` without detached fire-and-forget wrappers.
3. **Measure sizes and allocation counts (Part 4b).** A global `operator new` hook tracks allocations only inside `scoped_new_audit` windows:
   - `io_scheduler::schedule()`, `async_read_some` over `io_scheduler`, and the full connect/write/read pipeline record `0` `operator new` calls.
   - `exec::any_sender` records `>= 1` allocation when the erased operation state exceeds its 64-byte small buffer.
   - Foreign `sync_wait` records `>= 1` allocation for `scheduler_executor::holder`.
   - Warmed `capy::task` keeps handle size at `sizeof(void*)` and records `0` global allocations.
4. **Compare pre-filled loopback reads (Part 4c).** Each batch pre-writes `32 x 64` bytes into the socket buffer and drains `6,400` total reads with both `capy::task` and pure `stdexec` `repeat_until`, verifying `0` steady-state global allocations in both loops.

## Tradeoffs and simplifications

- **Foreign scheduler allocation:** Resuming an arbitrary external `std::execution` scheduler inside Capy's `Executor::post(work_item&&)` interface uses one heap-allocated `holder` per transfer because the target scheduler's operation state size is unknown to `work_node`. Native `io_scheduler` skips `holder` and pays zero allocations.
- **Synchronous `operator new` window:** Auditing `scoped_new_audit` outside socket-pair creation isolates per-operation runtime allocations from one-time Winsock/socket handle setup.
- **No `std::execution::task` anywhere:** Coroutine measurements reflect `boost::capy::task` only.

## Checks and measurements

- Part 4a verifies `sizeof(capy::task<capy::results<std::size_t>>) == sizeof(void*)`, `pipe_new_calls == 0`, exact stack-PMR block cleanup (`live_blocks == 0`), and foreign `sync_wait` data delivery.
- Part 4b prints exact `sizeof(op)` and asserts `new_calls == 0` for `schedule()`, `async_read_some`, the multi-step pipeline, and warmed `capy::task`, alongside non-zero counts for `exec::any_sender` and foreign fallback.
- Part 4c verifies `6,400` socket reads complete with `0` global allocations in both `capy::task` and pure `stdexec` and prints measured `ns/op` on each toolchain.
