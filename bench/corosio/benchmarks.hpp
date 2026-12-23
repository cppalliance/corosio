//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef COROSIO_BENCH_BENCHMARKS_HPP
#define COROSIO_BENCH_BENCHMARKS_HPP

#include "../common/suite.hpp"

namespace corosio_bench {

/** Create the io_context benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_io_context_suite();

/** Create the socket throughput benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_socket_throughput_suite();

/** Create the socket latency benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_socket_latency_suite();

/** Create the HTTP server benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_http_server_suite();

/** Create the accept churn benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_accept_churn_suite();

/** Create the fan-out/fan-in benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_fan_out_suite();

/** Create the socket readiness-wait benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_socket_wait_suite();

/// EXPERIMENT ONLY: create the mixed request-size server suite.
template<auto Backend>
bench::benchmark_suite make_mixed_server_suite();

/** Create the Unix socket throughput benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_local_socket_throughput_suite();

/** Create the Unix socket latency benchmark suite.

    @tparam Backend A backend tag value (e.g., `epoll`).
*/
template<auto Backend>
bench::benchmark_suite make_local_socket_latency_suite();

} // namespace corosio_bench

#endif
