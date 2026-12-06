//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#include <boost/corosio/win_stream_handle.hpp>

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/detail/win_handle_service.hpp>
#include <boost/corosio/error.hpp>

#include "src/detail/use_backend_service.hpp"

namespace boost::corosio {

// IOCP handle buffer notes (for future maintainers):
// - Win32 ReadFile and WriteFile accept a single contiguous (lpBuffer, nBytes)
//   pair rather than a scatter/gather array. win_handle_base::start_io
//   therefore unrolls at most 1 non-empty buffer from buffer_param on the
//   stack and passes it directly to ReadFile/WriteFile without storing
//   redundant buffer pointer/length fields inside handle_io_op.

win_stream_handle::~win_stream_handle()
{
    close();
}

win_stream_handle::win_stream_handle(capy::execution_context& ctx)
    : io_object(handle(
          ctx,
          detail::use_backend_service<
              detail::stream_handle_service_of,
              detail::stream_handle_service>(ctx)))
{
}

std::error_code
win_stream_handle::assign(native_handle_type h) noexcept
{
    if (is_open())
        return make_error_code(error::already_open);
    auto& svc = static_cast<detail::stream_handle_service&>(h_.service());
    return svc.assign_stream_handle(get(), h);
}

capy::results<native_handle_type>
win_stream_handle::release() noexcept
{
    if (!is_open())
        return {
            make_error_code(std::errc::bad_file_descriptor),
            detail::invalid_native_handle};
    return get().release_handle();
}

void
win_stream_handle::close() noexcept
{
    if (!is_open())
        return;
    h_.service().close(h_);
}

native_handle_type
win_stream_handle::native_handle() const noexcept
{
    if (!h_)
        return ~native_handle_type{};
    return get().native_handle();
}

void
win_stream_handle::cancel() noexcept
{
    if (!is_open())
        return;
    get().cancel();
}

} // namespace boost::corosio

#endif // BOOST_COROSIO_HAS_IOCP
