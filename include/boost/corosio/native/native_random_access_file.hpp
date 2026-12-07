//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_NATIVE_RANDOM_ACCESS_FILE_HPP
#define BOOST_COROSIO_NATIVE_NATIVE_RANDOM_ACCESS_FILE_HPP

#include <boost/corosio/random_access_file.hpp>
#include <boost/corosio/backend.hpp>
#include <boost/corosio/detail/op_base.hpp>

#ifndef BOOST_COROSIO_MRDOCS
#if BOOST_COROSIO_HAS_EPOLL || BOOST_COROSIO_HAS_SELECT || \
    BOOST_COROSIO_HAS_KQUEUE
#include <boost/corosio/native/detail/posix/posix_random_access_file_service.hpp>
#endif

#if BOOST_COROSIO_HAS_URING
#include <boost/corosio/native/detail/uring/uring_random_access_file.hpp>
#endif

#if BOOST_COROSIO_HAS_IOCP
#include <boost/corosio/native/detail/iocp/win_random_access_file_service.hpp>
#endif
#endif // !BOOST_COROSIO_MRDOCS

namespace boost::corosio {

/** Reads and writes a file at arbitrary offsets, calling the backend directly.

    This class template inherits from @ref random_access_file. It
    shadows `read_some_at` / `write_some_at` with versions that call the
    backend implementation directly. The compiler can then inline
    through the entire call chain.

    Non-async operations (`open`, `close`, `size`, `resize`,
    `sync_data`, `sync_all`) remain unchanged and dispatch through
    the compiled library.

    A `native_random_access_file` IS-A `random_access_file` and
    can be passed to any function expecting `random_access_file&`,
    in which case virtual dispatch is used transparently.

    @note On POSIX platforms, file I/O is dispatched to a thread pool
    regardless of the chosen reactor backend. All three reactor tags
    (`epoll`, `select`, `kqueue`) therefore resolve to the same
    underlying implementation. The `Backend` template parameter
    exists for API symmetry with @ref native_tcp_socket and friends.
    The vtable savings are smaller relative to the thread-pool /
    overlapped-I/O cost than they are for socket operations.

    @tparam Backend A backend tag value (e.g., `epoll`, `iocp`).

    @par Thread Safety
    Same as @ref random_access_file.

    @par Example
    @par !example native_random_access_file

    @see @ref random_access_file, @ref epoll_t, @ref iocp_t
*/
template<auto Backend>
class native_random_access_file : public random_access_file
{
    using backend_type = decltype(Backend);
    using impl_type    = typename backend_type::random_access_file_type;
    using service_type = typename backend_type::random_access_file_service_type;

    impl_type& get_impl() noexcept
    {
        return *static_cast<impl_type*>(h_.get());
    }

    template<class MutableBufferSequence>
    struct native_read_at_awaitable
        : detail::bytes_op_base<native_read_at_awaitable<MutableBufferSequence>>
    {
        native_random_access_file& self_;
        std::uint64_t offset_;
        MutableBufferSequence buffers_;

        native_read_at_awaitable(
            native_random_access_file& self,
            std::uint64_t offset,
            MutableBufferSequence buffers) noexcept
            : self_(self)
            , offset_(offset)
            , buffers_(std::move(buffers))
        {
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().read_some_at(
                offset_, std::move(cont), ex, buffers_, token, &this->ec_,
                &this->bytes_);
        }
    };

    template<class ConstBufferSequence>
    struct native_write_at_awaitable
        : detail::bytes_op_base<native_write_at_awaitable<ConstBufferSequence>>
    {
        native_random_access_file& self_;
        std::uint64_t offset_;
        ConstBufferSequence buffers_;

        native_write_at_awaitable(
            native_random_access_file& self,
            std::uint64_t offset,
            ConstBufferSequence buffers) noexcept
            : self_(self)
            , offset_(offset)
            , buffers_(std::move(buffers))
        {
        }

        std::coroutine_handle<> dispatch(
            capy::coro_chain&& cont,
            capy::executor_ref ex,
            std::stop_token const& token) const
        {
            return self_.get_impl().write_some_at(
                offset_, std::move(cont), ex, buffers_, token, &this->ec_,
                &this->bytes_);
        }
    };

public:
    /** Construct a native random-access file from an execution context.

        @param ctx The execution context that owns this file.
    */
    explicit native_random_access_file(capy::execution_context& ctx)
        : random_access_file(handle(ctx, ctx.use_service<service_type>()))
    {
    }

    /** Construct a native random-access file from an executor.

        @param ex The executor whose context owns this file.
    */
    template<class Ex>
        requires(!std::same_as<
                    std::remove_cvref_t<Ex>,
                    native_random_access_file>) &&
        capy::Executor<Ex>
    explicit native_random_access_file(Ex const& ex)
        : native_random_access_file(ex.context())
    {
    }

    /// Move construct.
    native_random_access_file(native_random_access_file&&) noexcept = default;

    /// Move assign.
    native_random_access_file&
    operator=(native_random_access_file&&) noexcept = default;

    /// Copy construction is disabled; the handle is uniquely owned.
    native_random_access_file(native_random_access_file const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    native_random_access_file&
    operator=(native_random_access_file const&) = delete;

    /** Asynchronously read at the given offset.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref random_access_file::read_some_at.

        @param offset The byte offset to read at.
        @param buffers The buffers to read into.

        @return An awaitable yielding the error code and the byte count read.
    */
    template<capy::MutableBufferSequence MB>
    [[nodiscard]] auto read_some_at(std::uint64_t offset, MB const& buffers)
    {
        return native_read_at_awaitable<MB>(*this, offset, buffers);
    }

    /** Asynchronously write at the given offset.

        Calls the backend implementation directly, bypassing virtual
        dispatch. Otherwise identical to @ref random_access_file::write_some_at.

        @param offset The byte offset to write at.
        @param buffers The buffer data to write.

        @return An awaitable yielding the error code and the byte count written.
    */
    template<capy::ConstBufferSequence CB>
    [[nodiscard]] auto write_some_at(std::uint64_t offset, CB const& buffers)
    {
        return native_write_at_awaitable<CB>(*this, offset, buffers);
    }
};

} // namespace boost::corosio

#endif // BOOST_COROSIO_NATIVE_NATIVE_RANDOM_ACCESS_FILE_HPP
