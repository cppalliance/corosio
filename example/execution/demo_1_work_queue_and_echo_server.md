# Demo 1: Unified Work Queue and Pure-Sender TCP Echo Server

## What this demo runs

This demo shows how `std::execution` senders, non-coroutine `capy::work_node` callbacks, and `capy::task` coroutines share a single `corosio::io_context` over real loopback TCP sockets.

- **Part 1a:** Posts a `stdexec::schedule` sender, an intrusive `work_node` callback, a `capy::task` socket writer, and a pure-sender socket reader into one `io_context`, then tests mid-flight `~io_context()` teardown.
- **Part 1b:** Builds a single-session pure-sender echo pipeline first, then scales it into a fixed-slot concurrent TCP echo server with zero `capy::task` frames inside the server.

## Why this boundary matters

`std::execution` gives us four clean concepts (`scheduler`, `sender`, `receiver`, `operation_state`) and lazy pipe composition. Corosio gives us production IOCP, `epoll`, `kqueue`, and `io_uring` sockets driven by `capy::work_queue` and `capy::root_work_base`.

Instead of building a second event loop inside `std::execution`, `io_scheduler` maps `schedule()` directly onto `capy::work_node` (24 bytes, zero heap allocation). When `io_context` runs, every model executes in order on one reactor loop. When `io_context` shuts down mid-flight, queued sender operation states receive `set_stopped()`, and parked socket coroutine chains unwind cleanly from leaf to root.

## Step-by-step walkthrough

1. **Derive `schedule_op` from `capy::work_node`.** `io_scheduler::schedule_op` inherits `capy::work_node`. Calling `start()` checks the receiver stop token first and otherwise posts `work_item{this}` directly into `io_context` with no heap allocation. `do_resume` checks the receiver stop token (delivering `set_stopped()` if stopped, or `set_value()` otherwise), and `do_destroy` delivers `set_stopped()`.
2. **Mix all four models on live loopback sockets (Part 1a).** `schedule()`, `intrusive_work_item`, `capy::task` over `write()`, and pure-sender `async_read_some` share the same `io_context` and complete cleanly.
3. **Verify abrupt `~io_context()` teardown.** `defer_awaitable` builds `deep_socket_a -> deep_socket_b -> deep_socket_c` inside `start()` after installing the receiver's `pmr` allocator, opens a `tcp_socket` inside the leaf frame, and parks in `read_some()`. While a `schedule()` sender and a `work_node` callback also sit in the queue, `client_ioc` resets. Every `tcp_socket` unwinds (`c local`, `b local`, `a local`) while `io_context` services are still valid, `set_stopped()` reaches both sender receivers, and `tracking_memory_resource` reports zero live blocks.
4. **Build the single-session echo pipeline (Part 1b, step 1).** `make_echo_session_sender` loops with `exec::repeat_until`: `async_read_some` reads into a fixed 4 KB buffer, `async_write` writes the full reply, and `upon_error` turns `capy::cond::eof` into loop completion (`true`) without throwing exceptions.
5. **Scale to a concurrent fixed-slot echo server (Part 1b, step 2).** `sender_echo_server` allocates 4 reusable `echo_slot` objects up front, runs one accept loop at a time (so `tcp_acceptor` never sees concurrent accepts), hands each connection to an idle slot, and waits cleanly with an intrusive `work_node` when all 4 slots are busy.

## Tradeoffs and simplifications

- **Fixed worker slots vs dynamic allocation:** Preallocating 4 reusable `slot_t` records and operation-state storage caps concurrency at 4 active connections without dynamic per-session slot growth (though bridging `ex::inplace_stop_token` into `std::stop_source` allocates stop state on libstdc++ per adapted I/O op). Demo 5 removes that fixed cap with `counting_scope`.
- **Error recording in `upon_error`:** `make_echo_session_sender` stores any unexpected `std::error_code` on `echo_session_state::ec` and exits the `repeat_until` loop cleanly on `eof`. This avoids `variant_sender` boilerplate at the session boundary.
- **Socket lifetime rule on teardown:** `tcp_socket` destructors must run before `io_context::destroy()` frees socket services. Owning the socket inside the unwound coroutine frame guarantees safe teardown order.

## Checks and measurements

- Part 1a normal run verifies that all 6 completion log entries fire (with the 3 posted work items in FIFO order followed by coroutine write and pure-sender read completions) and `"ping"` transfers intact across real TCP sockets.
- Part 1a teardown verifies `cb_destroyed == true`, `!cb_ran`, `stopped == 2`, exact unwind order `{"c local", "b local", "a local"}`, and `live_blocks == 0`.
- Part 1b verifies single-session echo (`"hello std::execution over sockets!"`) and concurrent 6-client echo over 4 server slots (`ok_count == 6`, `sessions_served == 6`).
