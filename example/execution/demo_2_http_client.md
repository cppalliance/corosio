# Demo 2: Pure-Sender HTTP/1.1 Client, Timeouts, and Lossless `(ec, n)`

## What this demo runs

This demo implements a sender-composed asynchronous HTTP/1.1 client with zero user-authored coroutine frames inside the client pipeline, paired with offline negative tests and a four-way comparison of partial-success read adapters.

- **Part 2a:** Runs a sender-composed `stdexec` HTTP/1.1 `GET` pipeline against `http://boost.org/` by default (or any `http://host[:port][/path]` argument on the command line), printing the reply. Passing `--self-test` skips the external network call for offline CTest runs. (Timed operations through `async_connect_for` and `async_read_some_for` delegate to `corosio::timeout`, which starts an internal `make_timeout` timer coroutine.)
- **Part 2b:** Launches an in-process `corosio::tcp_server` over loopback and tests `GET /hello`, `connection_refused` on an unbound port, `corosio::timeout` expiry, and `corosio::delay` driving `inplace_stop_source::request_stop()`.
- **Part 2c:** Compares four lossless ways to handle `(error_code, byte_count)` when a server sends partial chunks before TCP `FIN` without `Content-Length`.

## Why this boundary matters

In `std::execution`, an operation normally routes either to `set_value(...)` or to `set_error(E)`, not both at once. Real socket `read_some` and `write_some` operations often transfer positive bytes and report `eof` or `connection_reset` on the same completion. If a generic `as_sender` wrapper split `capy::results<std::size_t>` automatically by moving `n` into `set_value(n)` and `ec` into `set_error(ec)`, any partial transfer accompanying an error would vanish.

`corosio_exec.hpp` rejects automatic channel splitting on compound `(error_code, ...)` results with a `static_assert`, then offers clean zero-allocation alternatives so callers always keep every transferred byte.

## Step-by-step walkthrough

1. **Compose DNS, multi-endpoint connect, write, and read loops in `make_http_get_sender`.** `async_resolve` populates resolved endpoints, `repeat_until` tries each endpoint via `async_connect_for` until one succeeds, `async_write` sends the HTTP/1.1 `GET` header, and a second `repeat_until` reads response chunks with `async_read_some_for`.
2. **Test real errors and cancellations on loopback (Part 2b).** Connecting to a closed port delivers `std::errc::connection_refused`, reading from a stalled handler past `50ms` delivers `capy::cond::timeout`, and racing `async_delay(30ms)` to call `request_stop()` delivers `set_stopped()` cleanly.
3. **Compare all four lossless `(ec, n)` adapters (Part 2c).** Small 7-byte read buffers drain `/partial` through:
   - `async_read_some(sock, buf, &n)`: writes `n` before `upon_error` runs, preserving partial bytes on `eof`.
   - `as_results_sender(sock.read_some(buf))`: delivers `capy::results<std::size_t>` intact through `set_value`, avoiding `upon_error` completely.
   - `defer_awaitable` wrapping `capy::task<std::error_code>`: handles `[ec, n]` inside the coroutine and returns `std::error_code` for clean `set_value()` vs `set_error(ec)`.
   - Direct `capy::task<>` launched via `capy::run_async`: unpacks `[ec, n]` directly with zero adapter wrapper.

## Tradeoffs and simplifications

- **Out-of-band `bytes_out` vs `set_value(results<...>)`:** `async_read_some(..., &n)` matches `repeat_until` error control flow with zero coroutine frames at the cost of a pointer into caller state; `as_results_sender` avoids pointers altogether by passing `[ec, n]` on the value channel.
- **No `std::execution::task` anywhere:** Coroutine examples and server workers use `boost::capy::task`, keeping all coroutine allocation and teardown under Capy's `frame_allocator` and `root_work_base` guarantees.
- **IPv6-to-IPv4 connect fallback:** Trying each resolved endpoint inside `repeat_until` lets live requests to dual-stack hosts succeed even on IPv4-only networks.

## Checks and measurements

- Part 2a verifies live `http://boost.org/` resolution, full request write, and non-empty `HTTP/1.` response when run without `--self-test`.
- Part 2b verifies `200 OK` loopback replies, `std::errc::connection_refused`, `capy::cond::timeout`, and `set_stopped()` cancellation under `corosio::delay`.
- Part 2c verifies identical `"part1-part2-eof"` recovery across all four read patterns and prints exact `sizeof` sizes for `read_some_awaitable`, `out_awaitable`, `results_awaitable_sender`, and `capy::task<std::error_code>`.
