# Demo 3: `stdexec::when_all` Fan-Out and Bidirectional Compute Offload

## What this demo runs

This demo shows how `std::execution` structured composition and parallel compute integrate in both directions with Corosio networking.

- **Part 3a:** Runs four concurrent loopback TCP requests inside `stdexec::when_all` without `std::shared_ptr`, then verifies that a `40ms` timeout on one branch cancels a live sibling `tcp_socket` read cleanly.
- **Part 3b (Direction A):** Runs a pure `stdexec` server (zero coroutine frames) that reads a 4 KB payload on `io_scheduler`, slices it in place without copies, hashes all four 1 KB blocks in parallel on `exec::static_thread_pool` via `continues_on` and `bulk(stdexec::par, ...)`, returns to `io_scheduler` via `continues_on`, and keeps `std::error_code` I/O errors separate from `std::exception_ptr` compute faults.
- **Part 3c (Direction B):** Runs a `corosio::tcp_server` worker in `boost::capy::task` that consumes a parallel `stdexec::bulk` graph through `await_sender`, returning both hashed replies and caught offloaded exceptions onto the `io_context` thread.

## Why this boundary matters

Network I/O belongs on an asynchronous reactor loop (`io_context`), while CPU-heavy work belongs on a thread pool. Moving between them safely requires two guarantees: keeping the event loop alive (`capy::work_guard`) while compute runs off-thread, and never copying buffered socket bytes per chunk across the transition.

`stdexec::when_all`, `continues_on`, and `bulk` express that data flow declaratively, while Corosio and Capy manage socket cancellation, `work_guard` accounting, and safe resumption onto the `io_context` executor.

## Step-by-step walkthrough

1. **Fan out and cancel siblings with `when_all` (Part 3a).** `when_all` connects four `make_ping_sender` pipelines backed by fixed stack array state. On the negative run, one branch hits `async_read_some_for(..., 40ms)` and emits `capy::cond::timeout`, causing `when_all` to trigger its stop token and cancel the parked sibling read (`set_stopped`) before closing both sockets.
2. **Offload compute from a pure-sender pipeline (Part 3b).** After receiving 4096 bytes into `rx_buf`, the pipeline builds four `std::span<char const>` views and acquires `capy::work_guard` so `ioc.run()` waits for the thread pool hop. `continues_on(compute_pool)` + `bulk(par, 4, ...)` computes FNV-1a digests across worker threads, `continues_on(io_sched)` returns to the I/O thread to send the hex digests, and a fault probe confirms `std::runtime_error` reaches `outcome_receiver` via `std::exception_ptr` without touching `std::error_code`.
3. **Consume `stdexec` compute from `corosio::tcp_server` (Part 3c).** `offload_worker` reads the request inside `capy::task`, awaits `await_sender(starts_on(pool, ...) | bulk(par, ...))`, verifies execution returns to `ioc.get_executor().running_in_this_thread()`, and catches a simulated `"FAIL!"` worker exception inside a normal `try/catch`.

## Tradeoffs and simplifications

- **Explicit `work_guard` across `continues_on`:** A single-thread `ioc.run()` returns when `io_context` runs out of queued I/O items. Holding `capy::work_guard` inside the session state keeps `ioc.run()` alive across `compute_pool` hops; `await_sender` handles this work accounting automatically for coroutine callers.
- **No `std::execution::task` anywhere:** Coroutine endpoints stay on `boost::capy::task`, so `corosio::tcp_server` workers reuse Capy's allocator and teardown guarantees while calling `stdexec` compute pipelines freely.
- **Direct error channel separation:** Socket errors remain `std::error_code` (`capy::cond::timeout`, `eof`), while worker thread exceptions travel via `std::exception_ptr`.

## Checks and measurements

- Part 3a verifies all four `"pong-0\n"`..`"pong-3\n"` replies arrive via `when_all`, and confirms `branch0_entered_read` and `branch0_stopped` both hold when the sibling times out.
- Part 3b verifies zero-copy parallel digests match sequential FNV-1a hashes, confirms `worker_tids[i] != io_read_tid` and `io_read_tid == io_write_tid`, and verifies `std::runtime_error` arrives intact in `std::exception_ptr`.
- Part 3c verifies concurrent `corosio::tcp_server` hash clients and `"ERR:await_sender_fault\n"` exception recovery on the `io_context` thread.
