# Demo 5: Structured Dynamic Concurrency with `counting_scope`

## What this demo runs

This demo demonstrates dynamic runtime-sized concurrency over real TCP sockets using both `stdexec::counting_scope` and Capy's `root_work_base`-powered `counting_scope`.

- **Part 5a:** Uses `stdexec::counting_scope` and `stdexec::spawn` on `io_scheduler` to manage a runtime-sized batch of pure-sender TCP sessions (zero coroutines), plus `scope.request_stop()` cancellation across live socket reads before `scope.join()`.
- **Part 5b:** Implements `corosio_exec::counting_scope` directly on `capy::root_work_base` and `capy::coro_chain`, running dynamic mixed `capy::task` and `stdexec::bulk` sessions, propagating sibling cancellation when one branch throws, and unwinding nested socket tasks cleanly under abrupt `~io_context()`.

## Why this boundary matters

Static combinators such as `when_all` handle fixed compile-time graphs well, while network servers often accept or open a runtime-determined number of concurrent tasks. Both `stdexec::counting_scope` and Capy's `root_work_base` solve this without detached fire-and-forget lifetime bugs.

By storing the `Ex` executor and `capy::root_work_base` directly inside each spawned branch, `corosio_exec::counting_scope` tracks arbitrary `capy::task` sessions with zero trampoline coroutine frames, propagates stop tokens automatically, and unwinds parked sockets innermost-first if the `io_context` shuts down mid-flight.

## Step-by-step walkthrough

1. **Spawn dynamic pure-sender socket sessions (Part 5a).** `stdexec::spawn` associates each `async_connect` + `async_write` + `repeat_until(async_read_some)` pipeline with `stdexec::counting_scope`, swallowing handled errors via `upon_error` to satisfy `spawn`'s `set_value` / `set_stopped` completion rule, then awaits `starts_on(io_sched, scope.join())`. On the cancel run, `async_delay(35ms)` fires `scope.request_stop()`, canceling all three parked socket reads before `join()` completes.
2. **Mix dynamic `capy::task` and `stdexec::bulk` work (Part 5b-1).** Inside an outer `capy::task`, `corosio_exec::counting_scope` spawns even branches as socket coroutines and odd branches as socket coroutines awaiting `stdexec::bulk(stdexec::par, ...)` via `await_sender`, then resumes after `co_await scope.join()`.
3. **Cancel siblings on exception (Part 5b-2).** One branch throws `std::runtime_error("scope_branch_boom")`. `on_exception()` records the first exception and calls `stop_.request_stop()`, canceling the sibling parked on `hold\n`, and `scope.join()` rethrows the exception to the caller.
4. **Verify abrupt `~io_context()` teardown (Part 5b-3).** Two 3-level socket chains (`scope_deep_a -> b -> c`) park in `read_some()` while `orchestrator` suspends on `scope.join()`. Destroying `client_ioc` unwinds both socket chains innermost-first (`c local`, `b local`, `a local`) and then unwinds `orchestrator` from `join()`, leaving `live_blocks == 0` and zero `std::terminate()`.

## Tradeoffs and simplifications

- **`stdexec::spawn` allocation vs `counting_scope::branch` PMR allocation:** `stdexec::spawn` allocates an internal operation state per spawned sender; `corosio_exec::counting_scope::spawn` allocates its `root_work_base` branch node from the active thread-local `frame_allocator` (matching `capy::task` frames with zero trampoline coroutines).
- **No `std::execution::task` anywhere:** Dynamic coroutine sessions run on `boost::capy::task` while dynamic pure-sender sessions run with zero coroutine frames.
- **Error mapping for `stdexec::spawn`:** `stdexec::spawn` forbids unhandled error completions at compile time, so `upon_error` handles socket error conditions inside each spawned pipeline.

## Checks and measurements

- Part 5a verifies 5 dynamic pure-sender sessions transfer exact replies and `scope.request_stop()` cancels all 3 active socket reads cleanly before `scope.join()` finishes.
- Part 5b verifies 4 mixed `capy::task` + `stdexec::bulk` branches complete, sibling `capy::cond::canceled` arrives when a peer throws, and abrupt `~io_context()` teardown produces two exact `{"c local", "b local", "a local"}` unwind traces with `live_blocks == 0`.
