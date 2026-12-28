//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_HPP
#define BOOST_COROSIO_HPP

#include <boost/corosio/backend.hpp>
#include <boost/corosio/connect.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/endpoint.hpp>
#include <boost/corosio/error.hpp>
#include <boost/corosio/family.hpp>
#include <boost/corosio/file_base.hpp>
#include <boost/corosio/host_name.hpp>
#include <boost/corosio/io_context.hpp>
#include <boost/corosio/ip_address.hpp>
#include <boost/corosio/ipv4_address.hpp>
#include <boost/corosio/ipv6_address.hpp>
#include <boost/corosio/message_flags.hpp>
#include <boost/corosio/posix_stream_descriptor.hpp> // POSIX-only; self-guarded
#include <boost/corosio/random_access_file.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/signal_set.hpp>
#include <boost/corosio/socket_option.hpp>
#include <boost/corosio/stream_file.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_server.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/timeout.hpp>
#include <boost/corosio/udp_socket.hpp>
#include <boost/corosio/wait_traits.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/win_object_handle.hpp> // Windows-only; self-guarded
#include <boost/corosio/win_random_access_handle.hpp> // Windows-only; self-guarded
#include <boost/corosio/win_stream_handle.hpp> // Windows-only; self-guarded

#include <boost/corosio/local_connect_pair.hpp>
#include <boost/corosio/local_endpoint.hpp>
#include <boost/corosio/local_stream_socket.hpp>
#include <boost/corosio/local_stream_acceptor.hpp>

// local_datagram_socket.hpp is POSIX-only; Windows does not
// support AF_UNIX datagram sockets (SOCK_DGRAM).
#include <boost/corosio/detail/platform.hpp>
#if BOOST_COROSIO_POSIX
#include <boost/corosio/local_datagram_socket.hpp>
#endif

#include <boost/corosio/tls_context.hpp>
#include <boost/corosio/openssl_stream.hpp>
#include <boost/corosio/tls_session.hpp>
#include <boost/corosio/tls_stream.hpp>
#include <boost/corosio/wolfssl_stream.hpp>

#endif
