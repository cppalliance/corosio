//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

// Every member of tls_stream is inline. A Windows DLL exports them only if one
// of its own sources includes this header. A backend outside the library needs
// them, because its class derives from tls_stream.
#include <boost/corosio/tls_stream.hpp>
