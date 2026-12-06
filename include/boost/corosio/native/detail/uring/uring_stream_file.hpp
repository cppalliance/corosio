//
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_STREAM_FILE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_STREAM_FILE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <boost/corosio/detail/file_service.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/native/detail/uring/uring_file_ops.hpp>
#include <boost/corosio/native/detail/uring/uring_file_service_base.hpp>
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/posix/large_file.hpp>
#include <boost/corosio/native/detail/validate_fd.hpp>
#include <boost/corosio/stream_file.hpp>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace boost::corosio::detail {

class uring_stream_file_service;

/** Native io_uring stream-file implementation.

    Async `read_some` / `write_some` submit `IORING_OP_READV` /
    `IORING_OP_WRITEV` with `offset == -1` (kernel f_pos). All
    metadata operations (open, size, resize, sync, seek, close)
    are synchronous syscalls.

    @par Thread Safety
    Concurrent `read_some` / `write_some` calls on the same file
    interleave at the kernel level (matches POSIX `read(2)` /
    `write(2)` semantics on a shared positional fd).

    @note On `O_APPEND` open this backend relies on the kernel's
    `f_pos` rather than tracking the offset in user space. Writes
    still go to EOF atomically per `O_APPEND` semantics, but
    `seek(0, seek_cur)` immediately after an append-mode open
    returns `0` (the current f_pos), not the file size — observably
    different from the POSIX backend, which seeds an internal offset
    to size-at-open. Both behaviours are valid; documented for
    cross-backend symmetry.
*/
class BOOST_COROSIO_DECL uring_stream_file final
    : public stream_file::implementation
    , public intrusive_list<uring_stream_file>::node
{
    friend class uring_stream_file_service;

    int fd_                         = -1;
    uring_scheduler* sched_         = nullptr;
    uring_stream_file_service* svc_ = nullptr;

    // Per-fd op slots — embedded to eliminate per-call heap allocation.
    // Single-pending invariant per slot.
    uring_file_read_op rd_;
    uring_file_write_op wr_;

public:
    explicit uring_stream_file(
        uring_stream_file_service& svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , svc_(&svc)
    {
    }

    ~uring_stream_file() override
    {
        close_file();
    }

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after uring_stream_file_service for its complete type.
    void retire() noexcept override;

    /** Reset op slots for recycling.

        `close_file()` already drove fd_ to its closed value before the
        refcount reached zero; each op's own `prepare()` overwrites its
        state before the next use, so only the `stop_cb` invariant is
        worth asserting here.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        BOOST_COROSIO_ASSERT(!rd_.stop_cb);
        BOOST_COROSIO_ASSERT(!wr_.stop_cb);
    }

    // -- io_stream::implementation --

    std::coroutine_handle<> read_some(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        std::stop_token,
        std::error_code*,
        std::size_t*) override;

    std::coroutine_handle<> write_some(
        capy::coro_chain&&,
        capy::executor_ref,
        buffer_param,
        std::stop_token,
        std::error_code*,
        std::size_t*) override;

    // -- stream_file::implementation --

    native_handle_type native_handle() const noexcept override
    {
        return fd_;
    }

    void cancel() noexcept override
    {
        if (fd_ >= 0)
            sched_->cancel_ops({&rd_, &wr_});
    }

    capy::results<std::uint64_t> size() const noexcept override
    {
        file_stat_t st;
        if (file_fstat(fd_, &st) < 0)
            return {make_err(errno), 0};
        return {std::error_code{}, static_cast<std::uint64_t>(st.st_size)};
    }

    std::error_code resize(std::uint64_t new_size) noexcept override
    {
        if (new_size > static_cast<std::uint64_t>(
                           (std::numeric_limits<file_off_t>::max)()))
            return make_err(EOVERFLOW);
        if (file_ftruncate(fd_, static_cast<file_off_t>(new_size)) < 0)
            return make_err(errno);
        return {};
    }

    std::error_code sync_data() noexcept override
    {
#if BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO
        if (::fdatasync(fd_) < 0)
#else
        if (::fsync(fd_) < 0)
#endif
            return make_err(errno);
        return {};
    }

    std::error_code sync_all() noexcept override
    {
        if (::fsync(fd_) < 0)
            return make_err(errno);
        return {};
    }

    capy::results<native_handle_type> release() noexcept override
    {
        // Flush while the fd is still open, so no queued SQE can name
        // a number the caller closes and recycles.
        if (fd_ >= 0)
            sched_->flush_after_cancel(fd_, {&rd_, &wr_});
        int fd = fd_;
        fd_    = -1;
        return {std::error_code{}, fd};
    }

    std::error_code assign(native_handle_type handle) noexcept override
    {
        // The public assign() guarantees the object is closed.
        if (auto ec = validate_file_fd(handle))
            return ec;

        fd_ = handle;
        return {};
    }

    capy::results<std::uint64_t>
    seek(std::int64_t offset, file_base::seek_basis origin) noexcept override
    {
        int whence;
        if (origin == file_base::seek_set)
            whence = SEEK_SET;
        else if (origin == file_base::seek_cur)
            whence = SEEK_CUR;
        else if (origin == file_base::seek_end)
            whence = SEEK_END;
        else
            return {make_err(EINVAL), 0};

        file_off_t r = file_lseek(fd_, static_cast<file_off_t>(offset), whence);
        if (r == static_cast<file_off_t>(-1))
            return {make_err(errno), 0};
        return {std::error_code{}, static_cast<std::uint64_t>(r)};
    }

    // -- Internal --

    /// Open the file. Synchronous; sets `fd_`. Caller is the service.
    std::error_code
    open_file(std::filesystem::path const& path, file_base::flags mode)
    {
        close_file();

        int oflags      = 0;
        unsigned access = static_cast<unsigned>(mode) & 3u;
        if (access == static_cast<unsigned>(file_base::read_write))
            oflags |= O_RDWR;
        else if (access == static_cast<unsigned>(file_base::write_only))
            oflags |= O_WRONLY;
        else
            oflags |= O_RDONLY;

        if ((mode & file_base::create) != file_base::flags(0))
            oflags |= O_CREAT;
        if ((mode & file_base::exclusive) != file_base::flags(0))
            oflags |= O_EXCL;
        if ((mode & file_base::truncate) != file_base::flags(0))
            oflags |= O_TRUNC;
        if ((mode & file_base::append) != file_base::flags(0))
            oflags |= O_APPEND;
        if ((mode & file_base::sync_all_on_write) != file_base::flags(0))
            oflags |= O_SYNC;

        oflags |= O_CLOEXEC;

        int fd = ::open(path.c_str(), oflags | large_file_open_flag, 0666);
        if (fd < 0)
            return make_err(errno);

        fd_ = fd;

#ifdef POSIX_FADV_SEQUENTIAL
        // Hint the page cache about the access pattern; matches the
        // POSIX backend.
        ::posix_fadvise(fd_, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif

        return {};
    }

    /// Cancel any in-flight ops and close the fd. Idempotent.
    void close_file() noexcept
    {
        if (fd_ >= 0)
        {
            // The kernel may run a queued pipe write as task work at
            // either kernel entry below; with the reader already gone
            // that raises SIGPIPE.
            scoped_sigpipe_block no_sigpipe;
            sched_->flush_after_cancel(fd_, {&rd_, &wr_});
            ::close(fd_);
            fd_ = -1;
        }
    }
};

inline std::coroutine_handle<>
uring_stream_file::read_some(
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    buffer_param buffers,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes)
{
    rd_.prepare(
        std::move(cont), ex, ec, bytes, fd_, /*file_offset=*/-1, sched_,
        detail::object_ref(this), buffers, token);
    sched_->work_started();

    // Closed-object contract outranks the zero-length no-op.
    if (fd_ < 0)
    {
        rd_.empty_buffer = false;
        rd_.res          = -EBADF;
        uring_scheduler::lock_type lock(sched_->dispatch_mutex());
        sched_->push_completed_locked(&rd_);
        return std::noop_coroutine();
    }

    if (rd_.empty_buffer || rd_.cancelled.load(std::memory_order_acquire))
    {
        uring_scheduler::lock_type lock(sched_->dispatch_mutex());
        sched_->push_completed_locked(&rd_);
        return std::noop_coroutine();
    }

    uring_submit_op(*sched_, &rd_);
    return std::noop_coroutine();
}

inline std::coroutine_handle<>
uring_stream_file::write_some(
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    buffer_param buffers,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes)
{
    wr_.prepare(
        std::move(cont), ex, ec, bytes, fd_, /*file_offset=*/-1, sched_,
        detail::object_ref(this), buffers, token);
    sched_->work_started();

    // Closed-object contract outranks the zero-length no-op.
    if (fd_ < 0)
    {
        wr_.empty_buffer = false;
        wr_.res          = -EBADF;
        uring_scheduler::lock_type lock(sched_->dispatch_mutex());
        sched_->push_completed_locked(&wr_);
        return std::noop_coroutine();
    }

    if (wr_.empty_buffer || wr_.cancelled.load(std::memory_order_acquire))
    {
        uring_scheduler::lock_type lock(sched_->dispatch_mutex());
        sched_->push_completed_locked(&wr_);
        return std::noop_coroutine();
    }

    uring_submit_op(*sched_, &wr_);
    return std::noop_coroutine();
}

/** Native io_uring stream-file service.

    Owns all `uring_stream_file` impls. Replaces
    `posix_stream_file_service` for the io_uring backend; registered
    under the abstract `file_service` key by `uring_t::construct`.
*/
class BOOST_COROSIO_DECL uring_stream_file_service final
    : public uring_file_service_base<
          uring_stream_file_service,
          file_service,
          uring_stream_file>
{
    using base_service = uring_file_service_base<
        uring_stream_file_service,
        file_service,
        uring_stream_file>;

public:
    explicit uring_stream_file_service(capy::execution_context& ctx)
        : base_service(ctx.use_service<uring_scheduler>())
    {
    }

    // construct / destroy / close / shutdown / scheduler() are inherited
    // from uring_file_service_base.

    std::error_code open_file(
        stream_file::implementation& impl,
        std::filesystem::path const& path,
        file_base::flags mode) override
    {
        return static_cast<uring_stream_file&>(impl).open_file(path, mode);
    }
};

inline void
uring_stream_file::retire() noexcept
{
    svc_->pool_.recycle(this);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_STREAM_FILE_HPP
