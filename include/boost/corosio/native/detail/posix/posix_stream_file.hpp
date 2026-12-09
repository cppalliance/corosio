//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_STREAM_FILE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_STREAM_FILE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/stream_file.hpp>
#include <boost/corosio/file_base.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/detail/dispatch_coro.hpp>
#include <boost/corosio/detail/scheduler_op.hpp>
#include <boost/corosio/detail/thread_pool.hpp>
#include <boost/corosio/detail/scheduler.hpp>
#include <boost/corosio/detail/buffer_param.hpp>
#include <boost/corosio/native/detail/coro_op.hpp>
#include <boost/corosio/native/detail/coro_op_complete.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/native/detail/posix/large_file.hpp>
#include <boost/corosio/native/detail/posix/posix_fd_gate.hpp>
#include <boost/corosio/native/detail/validate_fd.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/buffers.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <system_error>
#include <tuple>

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

/*
    POSIX Stream File Implementation
    =================================

    Regular files cannot be monitored by epoll/kqueue/select — the kernel
    always reports them as ready. Blocking I/O (pread/pwrite) is dispatched
    to a shared thread pool, with completion posted back to the scheduler.

    This follows the same pattern as posix_resolver: pool_work_item for
    dispatch, scheduler_op for completion, an object_ref keepalive on
    each op for lifetime while its pool work is in flight.

    Completion Flow
    ---------------
    1. read_some() sets up file_read_op, posts to thread pool
    2. Pool thread runs preadv() (blocking)
    3. Pool thread stores results, posts scheduler_op to scheduler
    4. Scheduler invokes op() which resumes the coroutine

    Single-Inflight Constraint
    --------------------------
    Only one asynchronous operation may be in flight at a time on a
    given file object. Concurrent read and write is not supported
    because both share offset_ without synchronization.
*/

namespace boost::corosio::detail {

class scheduler;
class posix_stream_file_service;

/** Stream file implementation for POSIX backends.

    Each instance contains embedded operation objects (read_op_, write_op_)
    that are reused across calls. This avoids per-operation heap allocation.
*/
class posix_stream_file final
    : public stream_file::implementation
    , public intrusive_list<posix_stream_file>::node
{
    friend class posix_stream_file_service;

public:
    static constexpr std::size_t max_buffers = 16;

    /** Operation state for a single file read or write.

        The coroutine, cancellation and keepalive machinery is inherited
        from `coro_op`; only the pool-path result state lives here.
    */
    struct file_op : coro_op
    {
        // Buffer data (copied from buffer_param at submission time)
        iovec iovecs[max_buffers];
        int iovec_count = 0;

        // Snapshotted at submission: assign() may replace fd_ and
        // offset_ while the worker runs.
        int fd                   = -1;
        std::uint64_t offset     = 0;
        std::uint64_t generation = 0;

        // Result storage (populated by worker thread)
        int errn                      = 0;
        std::size_t bytes_transferred = 0;

        // The op is work on this service's context, which outlives the
        // file the op is embedded in.
        posix_stream_file_service* svc = nullptr;

        file_op() = default;

        void reset() noexcept
        {
            iovec_count       = 0;
            errn              = 0;
            bytes_transferred = 0;
            is_read           = false;
            cancelled.store(false, std::memory_order_relaxed);
            stop_cb.reset();
            object_ref_.reset();
            ec_out    = nullptr;
            bytes_out = nullptr;
        }

        void operator()() override;
        void destroy() override;
    };

    /// Release the work an op holds on its service's context.
    static void
    release_work(posix_stream_file_service& svc) noexcept;

    /** Pool work item for thread pool dispatch. */
    struct pool_op : pool_work_item
    {
        posix_stream_file* file_ = nullptr;
        detail::object_ref ref_;
    };

    explicit posix_stream_file(posix_stream_file_service& svc) noexcept;

    /// Recycle into the owning service's pool. Defined out-of-line
    /// after posix_stream_file_service for its complete type.
    void retire() noexcept override;

    /** Reset op slots for recycling.

        `close_file()` already drove fd_ to its closed value before
        the refcount reached zero; each op's own `reset()` runs again
        before its next use, so only the `stop_cb` invariant is worth
        asserting here.

        @pre refs_ == 0, fd closed, no op in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        BOOST_COROSIO_ASSERT(gate_.idle());
        BOOST_COROSIO_ASSERT(!read_op_.stop_cb);
        BOOST_COROSIO_ASSERT(!write_op_.stop_cb);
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
        read_op_.request_cancel();
        write_op_.request_cancel();
    }

    capy::results<std::uint64_t> size() const noexcept override;
    std::error_code resize(std::uint64_t new_size) noexcept override;
    std::error_code sync_data() noexcept override;
    std::error_code sync_all() noexcept override;
    capy::results<native_handle_type> release() noexcept override;
    std::error_code assign(native_handle_type handle) noexcept override;
    capy::results<std::uint64_t>
    seek(std::int64_t offset, file_base::seek_basis origin) noexcept override;

    // -- Internal --

    /** Open the file and store the fd. */
    std::error_code
    open_file(std::filesystem::path const& path, file_base::flags mode);

    /** Close the file descriptor. */
    void close_file() noexcept;

private:
    posix_stream_file_service& svc_;
    int fd_               = -1;
    std::uint64_t offset_ = 0;

    // Bumped whenever the held file changes. A worker advances offset_
    // only if this still matches its op's snapshot; the mutex makes the
    // check and the advance one step against a concurrent assign().
    std::mutex offset_mutex_;
    /// Keeps fd_'s number allocated while a pool worker uses it.
    posix_fd_gate gate_;
    std::uint64_t generation_ = 0;

    file_op read_op_;
    file_op write_op_;
    pool_op read_pool_op_;
    pool_op write_pool_op_;

    void bump_generation() noexcept;

    static void do_read_work(pool_work_item*) noexcept;
    static void do_write_work(pool_work_item*) noexcept;
    static void destroy_read_work(pool_work_item*) noexcept;
    static void destroy_write_work(pool_work_item*) noexcept;
};

// ---------------------------------------------------------------------------
// Inline implementation
// ---------------------------------------------------------------------------

inline posix_stream_file::posix_stream_file(
    posix_stream_file_service& svc) noexcept
    : svc_(svc)
{
}

inline std::error_code
posix_stream_file::open_file(
    std::filesystem::path const& path, file_base::flags mode)
{
    close_file();

    int oflags = 0;

    // Access mode
    unsigned access = static_cast<unsigned>(mode) & 3u;
    if (access == static_cast<unsigned>(file_base::read_write))
        oflags |= O_RDWR;
    else if (access == static_cast<unsigned>(file_base::write_only))
        oflags |= O_WRONLY;
    else
        oflags |= O_RDONLY;

    // Creation flags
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

    fd_     = fd;
    offset_ = 0;
    gate_.open(fd);

    // Append mode: position at end-of-file (preadv/pwritev use
    // explicit offsets, so O_APPEND alone is not sufficient).
    if ((mode & file_base::append) != file_base::flags(0))
    {
        file_stat_t st;
        if (file_fstat(fd, &st) < 0)
        {
            int err = errno;
            gate_.close();
            fd_ = -1;
            return make_err(err);
        }
        offset_ = static_cast<std::uint64_t>(st.st_size);
    }

#ifdef POSIX_FADV_SEQUENTIAL
    ::posix_fadvise(fd_, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif

    return {};
}

inline void
posix_stream_file::bump_generation() noexcept
{
    std::lock_guard<std::mutex> lock(offset_mutex_);
    ++generation_;
}

inline void
posix_stream_file::close_file() noexcept
{
    bump_generation();
    gate_.close();
    fd_ = -1;
}

inline capy::results<std::uint64_t>
posix_stream_file::size() const noexcept
{
    file_stat_t st;
    if (file_fstat(fd_, &st) < 0)
        return {make_err(errno), 0};
    return {std::error_code{}, static_cast<std::uint64_t>(st.st_size)};
}

inline std::error_code
posix_stream_file::resize(std::uint64_t new_size) noexcept
{
    if (new_size >
        static_cast<std::uint64_t>((std::numeric_limits<file_off_t>::max)()))
        return make_err(EOVERFLOW);
    if (file_ftruncate(fd_, static_cast<file_off_t>(new_size)) < 0)
        return make_err(errno);
    return {};
}

inline std::error_code
posix_stream_file::sync_data() noexcept
{
#if BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO
    if (::fdatasync(fd_) < 0)
#else  // BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO
    if (::fsync(fd_) < 0)
#endif // BOOST_COROSIO_HAS_POSIX_SYNCHRONIZED_IO
        return make_err(errno);
    return {};
}

inline std::error_code
posix_stream_file::sync_all() noexcept
{
    if (::fsync(fd_) < 0)
        return make_err(errno);
    return {};
}

inline capy::results<native_handle_type>
posix_stream_file::release() noexcept
{
    // A queued op has already copied the fd number; it must not run
    // after the caller closes it and the number is recycled.
    cancel();
    if (!gate_.release())
        return {
            std::make_error_code(std::errc::device_or_resource_busy),
            invalid_native_handle};
    bump_generation();
    // Hand the descriptor back positioned where this stream stopped.
    if (offset_ <=
        static_cast<std::uint64_t>((std::numeric_limits<file_off_t>::max)()))
        std::ignore =
            file_lseek(fd_, static_cast<file_off_t>(offset_), SEEK_SET);
    int fd  = fd_;
    fd_     = -1;
    offset_ = 0;
    return {std::error_code{}, fd};
}

inline capy::results<std::uint64_t>
posix_stream_file::seek(
    std::int64_t offset, file_base::seek_basis origin) noexcept
{
    // We track offset_ ourselves (not the kernel fd offset)
    // because preadv/pwritev use explicit offsets.
    std::int64_t base;

    if (origin == file_base::seek_set)
    {
        base = 0;
    }
    else if (origin == file_base::seek_cur)
    {
        if (offset_ > static_cast<std::uint64_t>(
                          (std::numeric_limits<std::int64_t>::max)()))
            return {make_err(EOVERFLOW), 0};
        base = static_cast<std::int64_t>(offset_);
    }
    else if (origin == file_base::seek_end)
    {
        file_stat_t st;
        if (file_fstat(fd_, &st) < 0)
            return {make_err(errno), 0};
        if (st.st_size < 0 ||
            static_cast<std::uint64_t>(st.st_size) >
                static_cast<std::uint64_t>(
                    (std::numeric_limits<std::int64_t>::max)()))
            return {make_err(EOVERFLOW), 0};
        base = static_cast<std::int64_t>(st.st_size);
    }
    else
    {
        return {make_err(EINVAL), 0};
    }

    if (offset > 0 &&
        base > (std::numeric_limits<std::int64_t>::max)() - offset)
        return {make_err(EOVERFLOW), 0};

    // base >= 0, so base + offset cannot underflow INT64_MIN.
    std::int64_t new_pos = base + offset;

    if (new_pos < 0)
        return {make_err(EINVAL), 0};
    if (new_pos >
        static_cast<std::int64_t>((std::numeric_limits<file_off_t>::max)()))
        return {make_err(EOVERFLOW), 0};

    offset_ = static_cast<std::uint64_t>(new_pos);

    return {std::error_code{}, offset_};
}

// -- file_op completion handler --
// (read_some, write_some, do_read_work, do_write_work are
//  defined in posix_stream_file_service.hpp after the service)

inline void
posix_stream_file::file_op::operator()()
{
    stop_cb.reset();

    // Empty buffers never reach the pool (diverted at initiation), so
    // empty_buffer stays false and a 0-byte read is a genuine EOF.
    decode_results(
        ec_out, bytes_out, cancelled.load(std::memory_order_acquire),
        errn != 0 ? make_err(errn) : std::error_code{}, is_read,
        bytes_transferred, /*empty_buffer=*/false);

    // Move object_ref_ to a local so members remain valid through
    // dispatch — this may be the last reference keeping the parent
    // posix_stream_file (which embeds this file_op) alive.
    auto prevent_destroy = std::move(object_ref_);
    auto c               = std::move(cont);
    auto e               = ex;
    release_work(*svc);
    dispatch_coro(e, std::move(c)).resume();
}

inline void
posix_stream_file::file_op::destroy()
{
    // Copied first: the abandon may unwind the frame at once, destroying
    // the file, and with it this op.
    auto* s = svc;
    destroy_awaiting();
    release_work(*s);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_STREAM_FILE_HPP
