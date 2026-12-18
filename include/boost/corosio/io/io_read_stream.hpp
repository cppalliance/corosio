//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_IO_IO_READ_STREAM_HPP
#define BOOST_COROSIO_IO_IO_READ_STREAM_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/op_base.hpp>
#include <boost/corosio/io/io_object.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/capy/results.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/await_context.hpp>

#include <boost/capy/ex/coro_chain.hpp>

#include <coroutine>
#include <cstddef>
#include <stop_token>
#include <system_error>

namespace boost::corosio {

/** Reads bytes from a stream asynchronously.

    Provides the `read_some` operation via a pure virtual
    `do_read_some` dispatch point. Concrete classes override
    `do_read_some` to route through their implementation.

    Uses virtual inheritance from @ref io_object so that
    @ref io_stream can combine this with @ref io_write_stream
    without duplicating the `io_object` base.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe.

    @see @ref io_write_stream, @ref io_stream, @ref io_object
*/
class BOOST_COROSIO_DECL io_read_stream : virtual public io_object
{
protected:
    /// Awaitable for async read operations.
    template<class MutableBufferSequence>
    struct read_some_awaitable
        : detail::bytes_op_base<read_some_awaitable<MutableBufferSequence>>
    {
    private:
        friend io_read_stream;

        read_some_awaitable(
            io_read_stream& ios, MutableBufferSequence buffers) noexcept
            : ios_(ios)
            , buffers_(std::move(buffers))
        {
        }

        friend detail::bytes_op_base<
            read_some_awaitable<MutableBufferSequence>>;
        io_read_stream& ios_;
        MutableBufferSequence buffers_;

        detail::op_slot* busy_flag() const noexcept
        {
            return ios_.busy_flag(detail::op_read);
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return ios_.do_read_some(
                std::move(cont), ex, buffers_, token, &this->ec_,
                &this->bytes_);
        }
    };

    /** Dispatch a read through the concrete implementation.

        @param cont Coroutine chain to resume on completion.
        @param ex Executor for dispatching the completion.
        @param buffers Target buffer sequence.
        @param token Stop token for cancellation.
        @param ec Output error code.
        @param bytes Output bytes transferred.

        @return Coroutine handle to resume immediately.
    */
    virtual std::coroutine_handle<> do_read_some(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        detail::buffer_param buffers,
        std::stop_token const& token,
        std::error_code* ec,
        std::size_t* bytes) = 0;

    /// Default construct; the handle is supplied through @ref io_object.
    io_read_stream() noexcept = default;

    /// Move construct; the handle moves with @ref io_object.
    io_read_stream(io_read_stream&&) noexcept = default;
    /// Move assignment is disabled; reseating a live stream is not supported.
    io_read_stream& operator=(io_read_stream&&) noexcept = delete;
    /// Copy construction is disabled; the handle is uniquely owned.
    io_read_stream(io_read_stream const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    io_read_stream& operator=(io_read_stream const&) = delete;

public:
    /** Asynchronously read data from the stream.

        Suspends the calling coroutine and initiates a kernel-level
        read. The coroutine resumes when at least one byte is read,
        an error occurs, or the operation is cancelled.

        This stream must outlive the returned awaitable. The memory
        referenced by @p buffers must remain valid until the operation
        completes.

        A closed stream completes with `errc::bad_file_descriptor`.

        @param buffers The buffer sequence to read data into.

        @return An awaitable yielding `(error_code, std::size_t)`.

        @see @ref io_stream::write_some
    */
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto read_some(MB const& buffers)
    {
        return read_some_awaitable<MB>(*this, buffers);
    }
};

} // namespace boost::corosio

#endif
