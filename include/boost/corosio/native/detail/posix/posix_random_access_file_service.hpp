//
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RANDOM_ACCESS_FILE_SERVICE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RANDOM_ACCESS_FILE_SERVICE_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_POSIX

#include <boost/corosio/native/detail/posix/posix_random_access_file.hpp>
#include <boost/corosio/native/detail/reactor/reactor_scheduler.hpp>
#include <boost/corosio/detail/random_access_file_service.hpp>
#include <boost/corosio/detail/object_pool.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/detail/thread_pool.hpp>

#include <limits>
#include <vector>

namespace boost::corosio::detail {

/** Random-access file service for POSIX backends. */
class BOOST_COROSIO_DECL posix_random_access_file_service final
    : public random_access_file_service
{
    friend class posix_random_access_file;

public:
    explicit posix_random_access_file_service(capy::execution_context& ctx)
        : sched_(&get_scheduler(ctx))
        , pool_(ctx)
    {
    }

    ~posix_random_access_file_service() override = default;

    posix_random_access_file_service(posix_random_access_file_service const&) =
        delete;
    posix_random_access_file_service&
    operator=(posix_random_access_file_service const&) = delete;

    io_object::implementation* construct() override
    {
        return object_pool_.acquire(*this);
    }

    void destroy(io_object::implementation* p) override
    {
        auto& impl = static_cast<posix_random_access_file&>(*p);
        impl.cancel();
        impl.close_file();
        release(&impl);
    }

    void close(io_object::handle& h) override
    {
        if (h.get())
        {
            auto& impl = static_cast<posix_random_access_file&>(*h.get());
            impl.cancel();
            impl.close_file();
        }
    }

    std::error_code open_file(
        random_access_file::implementation& impl,
        std::filesystem::path const& path,
        file_base::flags mode) override
    {
        if (pool_unavailable())
            return std::make_error_code(std::errc::operation_not_supported);
        return static_cast<posix_random_access_file&>(impl).open_file(
            path, mode);
    }

    /** Check whether file I/O is unavailable on this context.

        The file thread pool completes cross-thread, which the
        lockless scheduler of the unsafe tier cannot accept.
    */
    bool pool_unavailable() const noexcept
    {
        return sched_->scheduler_locking_disabled();
    }

    void shutdown() override
    {
        // See uring_socket_service_base::shutdown(): snapshot under an
        // acquired reference, cancel+close without the pool lock held;
        // shutdown() sets shutting-down and takes the snapshot in one
        // critical section, so a close that drops the last ref deletes
        // rather than recycles.
        std::vector<posix_random_access_file*> live;
        object_pool_.shutdown(
            [&](posix_random_access_file* f)
            {
                acquire(f);
                live.push_back(f);
            });
        for (auto* f : live)
        {
            f->cancel();
            f->close_file();
            release(f);
        }
    }

    void post(scheduler_op* op)
    {
        sched_->post(op);
    }

    void work_started() noexcept
    {
        sched_->work_started();
    }

    void work_finished() noexcept
    {
        sched_->work_finished();
    }

    /** Return the thread pool that runs this service's file work.

        The pool's service is created on first use, so this can fail
        where a plain accessor could not. Its workers start later, on
        the first post, and a thread the system refuses there is
        reported by that post rather than thrown here.

        @throws std::bad_alloc If the service cannot be allocated.

        @return The context's shared blocking-I/O pool.

        @see thread_pool_ref::get
    */
    thread_pool& pool()
    {
        return pool_.get();
    }

private:
    scheduler* sched_;
    thread_pool_ref pool_;
    object_pool<posix_random_access_file> object_pool_;
};

// ---------------------------------------------------------------------------
// posix_random_access_file inline implementations (require complete service)
// ---------------------------------------------------------------------------

inline std::coroutine_handle<>
posix_random_access_file::read_some_at(
    std::uint64_t offset,
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    buffer_param param,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    // Closed-object contract outranks the zero-length no-op.
    if (fd_ < 0)
    {
        *ec        = make_error_code(std::errc::bad_file_descriptor);
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(cont));
    }

    capy::mutable_buffer bufs[max_buffers];
    auto count = param.copy_to(bufs, max_buffers);

    if (count == 0)
    {
        *ec        = {};
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(cont));
    }

    auto* op    = acquire_op();
    op->is_read = true;
    op->offset  = offset;
    op->fd      = fd_;

    op->iovec_count = static_cast<int>(count);
    for (int i = 0; i < op->iovec_count; ++i)
    {
        op->iovecs[i].iov_base = bufs[i].data();
        op->iovecs[i].iov_len  = bufs[i].size();
    }

    op->cont        = std::move(cont);
    op->ex          = ex;
    op->ec_out      = ec;
    op->bytes_out   = bytes_out;
    op->file_       = this;
    op->object_ref_ = detail::object_ref(this);
    op->start(token);

    svc_.work_started();

    {
        std::lock_guard<std::mutex> lock(ops_mutex_);
        outstanding_ops_.push_back(op);
    }

    static_cast<pool_work_item*>(op)->func_    = &raf_op::do_work;
    static_cast<pool_work_item*>(op)->destroy_ = &raf_op::destroy_work;
    if (auto pec = svc_.pool().post(static_cast<pool_work_item*>(op)))
    {
        // The pool is shutting down, or the system refused it a thread.
        // Nothing of this read went cross-thread, so it answers here
        // like the closed-descriptor and zero-length exits above rather
        // than through a completion the scheduler has to carry back.
        // The op never reached the queue: it unlinks, unwinds the
        // work count and recycles, and the coroutine resumes below.
        auto c = std::move(op->cont);
        op->discard();
        *ec        = pec;
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(c));
    }
    return std::noop_coroutine();
}

inline std::coroutine_handle<>
posix_random_access_file::write_some_at(
    std::uint64_t offset,
    capy::coro_chain&& cont,
    capy::executor_ref ex,
    buffer_param param,
    std::stop_token token,
    std::error_code* ec,
    std::size_t* bytes_out)
{
    // Closed-object contract outranks the zero-length no-op.
    if (fd_ < 0)
    {
        *ec        = make_error_code(std::errc::bad_file_descriptor);
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(cont));
    }

    capy::mutable_buffer bufs[max_buffers];
    auto count = param.copy_to(bufs, max_buffers);

    if (count == 0)
    {
        *ec        = {};
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(cont));
    }

    auto* op    = acquire_op();
    op->is_read = false;
    op->offset  = offset;
    op->fd      = fd_;

    op->iovec_count = static_cast<int>(count);
    for (int i = 0; i < op->iovec_count; ++i)
    {
        op->iovecs[i].iov_base = bufs[i].data();
        op->iovecs[i].iov_len  = bufs[i].size();
    }

    op->cont        = std::move(cont);
    op->ex          = ex;
    op->ec_out      = ec;
    op->bytes_out   = bytes_out;
    op->file_       = this;
    op->object_ref_ = detail::object_ref(this);
    op->start(token);

    svc_.work_started();

    {
        std::lock_guard<std::mutex> lock(ops_mutex_);
        outstanding_ops_.push_back(op);
    }

    static_cast<pool_work_item*>(op)->func_    = &raf_op::do_work;
    static_cast<pool_work_item*>(op)->destroy_ = &raf_op::destroy_work;
    if (auto pec = svc_.pool().post(static_cast<pool_work_item*>(op)))
    {
        // The pool is shutting down, or the system refused it a thread.
        // Nothing of this write went cross-thread, so it answers here
        // like the closed-descriptor and zero-length exits above rather
        // than through a completion the scheduler has to carry back.
        // The op never reached the queue: it unlinks, unwinds the
        // work count and recycles, and the coroutine resumes below.
        auto c = std::move(op->cont);
        op->discard();
        *ec        = pec;
        *bytes_out = 0;
        return dispatch_coro(ex, std::move(c));
    }
    return std::noop_coroutine();
}

// -- raf_op thread-pool work function --

inline void
posix_random_access_file::raf_op::do_work(pool_work_item* w) noexcept
{
    auto* op   = static_cast<raf_op*>(w);
    auto* self = op->file_;

    if (op->cancelled.load(std::memory_order_acquire))
    {
        op->errn              = ECANCELED;
        op->bytes_transferred = 0;
    }
    else if (
        op->offset >
        static_cast<std::uint64_t>(std::numeric_limits<file_off_t>::max()))
    {
        op->errn              = EOVERFLOW;
        op->bytes_transferred = 0;
    }
    else if (!self->gate_.enter(op->fd))
    {
        // Closed or replaced since this was queued.
        op->errn              = ECANCELED;
        op->bytes_transferred = 0;
    }
    else if (op->cancelled.load(std::memory_order_acquire))
    {
        // Closed and reopened onto the same number since the check
        // above: the gate admits the number, but not this op.
        self->gate_.leave();
        op->errn              = ECANCELED;
        op->bytes_transferred = 0;
    }
    else
    {
        ssize_t n;
        if (op->is_read)
        {
            do
            {
                n = file_preadv(
                    op->fd, op->iovecs, op->iovec_count,
                    static_cast<file_off_t>(op->offset));
            }
            while (n < 0 && errno == EINTR);
        }
        else
        {
            do
            {
                n = file_pwritev(
                    op->fd, op->iovecs, op->iovec_count,
                    static_cast<file_off_t>(op->offset));
            }
            while (n < 0 && errno == EINTR);
        }

        if (n >= 0)
        {
            op->errn              = 0;
            op->bytes_transferred = static_cast<std::size_t>(n);
        }
        else
        {
            op->errn              = errno;
            op->bytes_transferred = 0;
        }
        self->gate_.leave();
    }

    self->svc_.post(static_cast<scheduler_op*>(op));
}

inline std::error_code
posix_random_access_file::assign(native_handle_type handle) noexcept
{
    // The public assign() guarantees the object is closed.
    if (svc_.pool_unavailable())
        return std::make_error_code(std::errc::operation_not_supported);
    if (auto ec = validate_file_fd(handle))
        return ec;

    fd_ = handle;
    gate_.open(handle);
    return {};
}

inline void
posix_random_access_file::retire() noexcept
{
    svc_.object_pool_.recycle(this);
}

inline void
posix_random_access_file::release_work(
    posix_random_access_file_service& svc) noexcept
{
    svc.work_finished();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_POSIX

#endif // BOOST_COROSIO_NATIVE_DETAIL_POSIX_POSIX_RANDOM_ACCESS_FILE_SERVICE_HPP
