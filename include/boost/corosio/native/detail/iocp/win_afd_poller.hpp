//
// Copyright (c) 2026 Mohammad Nejati
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_POLLER_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_POLLER_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

// This header is included from the bottom of win_scheduler.hpp after
// the scheduler class is fully defined. Including it directly would
// circle back into a still-incomplete win_scheduler when the dtor's
// unique_ptr<win_afd_poller>::reset() is parsed. Diagnose that
// rather than emitting a confusing "incomplete type" error far away.
#ifndef BOOST_COROSIO_DETAIL_IOCP_WIN_SCHEDULER_BODY_DONE
#error "Include <boost/corosio/native/detail/iocp/win_scheduler.hpp> \
instead of including this header directly."
#endif

#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/corosio/shutdown_type.hpp>
#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/native/detail/iocp/win_afd.hpp>
#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_scheduler.hpp>
#include <boost/corosio/native/detail/iocp/win_windows.hpp>
#include <boost/corosio/native/detail/iocp/win_wsa_init.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <utility>
#include <vector>

namespace boost::corosio::detail {

/** Serves readiness waits through the completion port.

    IOCP has no documented primitive for socket readiness without I/O.
    A wait is a poll request to the AFD driver. It completes on the
    scheduler's port, so no thread polls.

    The waits of a socket share one request, see win_afd_state. Its
    handler resumes the waits whose events came and sends it again for
    the rest. A wait that needs events the pending request does not ask
    for cancels it, and the handler sends the wider one, as in wepoll.

    Per-wait lifecycle:
    1. wait() fills in the socket's op for that kind and marks it
       waiting.
    2. The request's handler clears the mark and completes the op. A
       zero error means the wait's events came. No wait reads SO_ERROR,
       which would reset it: the next read or write names the error.
    3. A canceller sets the op's cancelled flag and cancels the
       request. It completes nothing: the handler completes the op
       with ERROR_OPERATION_ABORTED, as the kernel's packet does for a
       cancelled read, and invoke_handler yields capy::cond::canceled.

    Requests are issued on helper handles, each shared by a group of
    sockets. A socket joins a group at its first wait and leaves it
    when it closes. Cancelling a request costs the kernel a walk over
    the requests pending on that handle, which the group size bounds.

    A socket whose provider keeps the base handle to itself is not
    served: its wait completes with WSAEOPNOTSUPP.

    Thread-safe: wait, shutdown and close may be called from any thread.

    There is no stop(): the services close every socket before the
    scheduler drains the port. A close cancels its socket's request,
    and the drain destroys the waits with the request's packet.
*/
class win_afd_poller : private win_wsa_init
{
public:
    /** Construct the poller.

        @param sched The scheduler whose port the requests complete on.

        @throws std::system_error If Winsock could not be started.
    */
    explicit win_afd_poller(win_scheduler& sched) : sched_(sched) {}

    /// Close the helper handles.
    ~win_afd_poller();

    win_afd_poller(win_afd_poller const&)            = delete;
    win_afd_poller& operator=(win_afd_poller const&) = delete;

    /** Wait until a socket is ready: the body of every `wait()`.

        @param st The state of the socket.
        @param self Keeps the socket until the wait completes.
        @param fd The socket, or `INVALID_SOCKET` when it is closed.
        @param refused The error to complete with when the socket does
            not support this wait, or 0.
    */
    std::coroutine_handle<> wait(
        win_afd_state& st,
        object_ref self,
        SOCKET fd,
        capy::coro_chain&& cont,
        capy::executor_ref d,
        wait_type w,
        std::stop_token const& token,
        std::error_code* ec,
        DWORD refused = 0);

    /// Cancel the waits of a socket that is closing or being released.
    void close(win_afd_state& st) noexcept;

    /** Record a local shutdown of a socket, which the driver does not
        report, and complete the pending waits it satisfies.

        Call after the shutdown succeeded.

        @param st The state of the socket.
        @param what The directions that were shut down.
    */
    void shutdown(win_afd_state& st, shutdown_type what) noexcept;

    /** Handle the packet of a socket's request.

        @param ov The request.
        @param err The error it completed with, or 0.

        @return `true` if a wait was resumed.
    */
    bool on_request(LPOVERLAPPED ov, DWORD err);

    /// Destroy the packet of a socket's request and the waits its
    /// handler was to complete, at shutdown.
    static void abandon(LPOVERLAPPED ov) noexcept;

private:
    // As in wepoll.
    static constexpr std::uint32_t sockets_per_group = 32;

    struct group
    {
        HANDLE helper         = nullptr;
        std::uint32_t sockets = 0;
    };

    void start(win_afd_wait_op& op, SOCKET fd);

    // The caller of these three holds st.mutex.
    DWORD attach(SOCKET fd, win_afd_state& st);
    void detach(win_afd_state& st) noexcept;
    void issue(win_afd_state& st, object_ref const& keep) noexcept;

    win_scheduler& sched_;

    std::mutex mutex_;
    // Helpers stay open until the destructor, so a canceller never
    // holds a handle that has been closed.
    std::vector<group> groups_;
    // No group below this index has room.
    std::size_t first_free_ = 0;
};

inline win_afd_poller::~win_afd_poller()
{
    for (auto const& g : groups_)
        ::CloseHandle(g.helper);
}

inline DWORD
win_afd_poller::attach(SOCKET fd, win_afd_state& st)
{
    SOCKET base = INVALID_SOCKET;
    if (DWORD const err = win_afd::base_socket(fd, base); err != 0)
        return err;

    std::lock_guard lock(mutex_);
    while (first_free_ < groups_.size() &&
           groups_[first_free_].sockets == sockets_per_group)
        ++first_free_;

    if (first_free_ == groups_.size())
    {
        DWORD err      = 0;
        HANDLE const h = win_afd::open_helper(err);
        if (h == nullptr)
            return err;

        // Nothing waits on the handle itself, so its event is not set.
        if (!::CreateIoCompletionPort(h, sched_.native_handle(), key_poll, 0) ||
            !::SetFileCompletionNotificationModes(
                h, FILE_SKIP_SET_EVENT_ON_HANDLE))
        {
            err = ::GetLastError();
            ::CloseHandle(h);
            return err != 0 ? err : static_cast<DWORD>(ERROR_GEN_FAILURE);
        }

        try
        {
            groups_.push_back(group{h, 0});
        }
        catch (...)
        {
            ::CloseHandle(h);
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }

    group& g = groups_[first_free_];
    ++g.sockets;
    st.base  = base;
    st.group = static_cast<std::uint32_t>(first_free_);
    st.helper.store(g.helper, std::memory_order_release);
    return 0;
}

inline void
win_afd_poller::detach(win_afd_state& st) noexcept
{
    st.helper.store(nullptr, std::memory_order_release);
    st.base = INVALID_SOCKET;

    std::lock_guard lock(mutex_);
    --groups_[st.group].sockets;
    if (st.group < first_free_)
        first_free_ = st.group;
}

inline void
win_afd_poller::issue(win_afd_state& st, object_ref const& keep) noexcept
{
    st.armed = st.wanted();
    if (st.armed == 0)
        return;

    win_afd_request& req          = st.request;
    static_cast<OVERLAPPED&>(req) = OVERLAPPED{};
    st.info.Timeout.QuadPart      = (std::numeric_limits<LONGLONG>::max)();
    st.info.NumberOfHandles       = 1;
    st.info.Exclusive             = FALSE;
    st.info.Handles[0].Handle     = reinterpret_cast<HANDLE>(st.base);
    st.info.Handles[0].Events     = st.armed;
    st.info.Handles[0].Status     = 0;

    // Counted before the packet can be consumed, as in on_pending.
    sched_.pending_io_.fetch_add(1, std::memory_order_acq_rel);

    // The context is what the port hands back. An OVERLAPPED starts
    // with the status block.
    LPOVERLAPPED const ov          = &req;
    win_afd::ntstatus const status = win_afd::device_io_control_file()(
        st.helper.load(std::memory_order_relaxed), nullptr, nullptr, ov,
        reinterpret_cast<win_afd::io_status_block*>(ov), win_afd::ioctl_poll,
        &st.info, sizeof(st.info), &st.info, sizeof(st.info));

    // A request the driver refuses outright queues no packet. One that
    // is ready at once queues it like one that pends.
    if (win_afd::is_error(status))
    {
        sched_.pending_io_.fetch_sub(1, std::memory_order_acq_rel);
        st.armed        = 0;
        DWORD const err = win_afd::status_to_error(status);
        for (auto& op : st.waits)
            if (std::exchange(op.waiting, false))
                sched_.on_completion(&op, err, 0);
        return;
    }

    // The packet's handler takes st.mutex first, so it finds these set.
    // Its dispatch finishes the work.
    sched_.work_started();
    req.socket = keep;
    st.phase   = win_afd_state::request_phase::pending;
}

inline std::coroutine_handle<>
win_afd_poller::wait(
    win_afd_state& st,
    object_ref self,
    SOCKET fd,
    capy::coro_chain&& cont,
    capy::executor_ref d,
    wait_type w,
    std::stop_token const& token,
    std::error_code* ec,
    DWORD refused)
{
    auto& op = st.waits[win_afd::wait_index(w)];

    op.object_ref_ = std::move(self);
    op.reset();
    op.cont      = std::move(cont);
    op.ex        = d;
    op.ec_out    = ec;
    op.bytes_out = nullptr;
    op.start(token);

    sched_.work_started();

    // Closed-object contract: complete with bad_file_descriptor
    // without touching the kernel.
    if (fd == INVALID_SOCKET)
        refused = WSAEBADF;

    if (refused != 0)
    {
        sched_.on_completion(&op, refused, 0);
        return std::noop_coroutine();
    }

    // Also the read wait. A zero-byte receive could serve a stream's,
    // but would discard the next datagram of a datagram socket. One
    // mechanism means one cancel path and no error mapping.
    start(op, fd);
    return std::noop_coroutine();
}

inline void
win_afd_poller::start(win_afd_wait_op& op, SOCKET fd)
{
    win_afd_state& st = op.state;
    std::unique_lock<win_mutex> lock(st.mutex);

    // A canceller that came before the op was marked found nothing to
    // cancel. One that comes later finds it waiting.
    if (op.cancelled.load(std::memory_order_acquire))
    {
        lock.unlock();
        sched_.on_completion(&op, ERROR_OPERATION_ABORTED, 0);
        return;
    }

    // Before attach: a socket the driver cannot serve is still ready
    // once shut down.
    if (st.locally_ready(op.kind))
    {
        lock.unlock();
        sched_.on_completion(&op, 0, 0);
        return;
    }

    if (st.helper.load(std::memory_order_relaxed) == nullptr)
    {
        if (DWORD const err = attach(fd, st); err != 0)
        {
            lock.unlock();
            sched_.on_completion(&op, err, 0);
            return;
        }
    }

    op.waiting = true;

    // The unlock is the last touch: after it another thread may
    // complete the wait, and recycle the socket or end the context.
    if (st.phase == win_afd_state::request_phase::idle)
        issue(st, op.object_ref_);
    else if ((win_afd::events_for_wait(op.kind) & ~st.armed) != 0)
        // The handler sends the request again, for all the waits.
        st.cancel_poll();
}

inline void
win_afd_poller::close(win_afd_state& st) noexcept
{
    // While the process holds a second handle to the socket, closing
    // this one leaves the request pending. What it reports from here on
    // is about a socket that is gone, and must not resume a wait the
    // next socket of this object starts.
    st.cancel_all();

    std::lock_guard<win_mutex> lock(st.mutex);
    st.local = 0;
    if (st.helper.load(std::memory_order_relaxed) != nullptr)
        detach(st);
}

inline void
win_afd_poller::shutdown(win_afd_state& st, shutdown_type what) noexcept
{
    std::lock_guard<win_mutex> lock(st.mutex);
    if (what != shutdown_send)
        st.local |= win_afd::poll_disconnect;
    if (what != shutdown_receive)
        st.local |= win_afd::poll_send;
    if ((st.local & win_afd::poll_disconnect) != 0 &&
        (st.local & win_afd::poll_send) != 0)
        st.local |= win_afd::poll_abort;

    // A cancelled wait is the request's handler to complete.
    for (auto& op : st.waits)
    {
        if (op.waiting && !op.cancelled.load(std::memory_order_acquire) &&
            st.locally_ready(op.kind))
        {
            op.waiting = false;
            sched_.on_completion(&op, 0, 0);
        }
    }

    // No wait left: cancel, or the request holds the context's work
    // forever. A wider need, such as the peer's close after a send
    // shutdown: the handler sends the request again.
    ULONG const want = st.wanted();
    if (want == 0 || (want & ~st.armed) != 0)
        st.cancel_poll();
}

inline bool
win_afd_poller::on_request(LPOVERLAPPED ov, DWORD err)
{
    auto& req         = *static_cast<win_afd_request*>(ov);
    win_afd_state& st = req.state;

    // Declared before the lock, so released after it.
    object_ref keep;
    overlapped_op* ready = nullptr;
    {
        std::lock_guard<win_mutex> lock(st.mutex);
        keep = std::move(req.socket);

        // Nothing to report: the request was cancelled, or
        // cancel_all() ran. Its socket may have closed since, and its
        // error is not the next socket's.
        ULONG events = 0;
        if (st.armed == 0 || err == ERROR_OPERATION_ABORTED)
            err = 0;
        else if (err == 0 && st.info.NumberOfHandles != 0)
            events = st.info.Handles[0].Events & st.armed;
        // After this side stopped sending, the peer's close leaves
        // nothing open: a hangup.
        if ((events & win_afd::poll_disconnect) != 0 &&
            (st.local & win_afd::poll_send) != 0)
            events |= win_afd::poll_abort;
        st.phase = win_afd_state::request_phase::idle;

        for (auto& op : st.waits)
        {
            if (!op.waiting)
                continue;
            DWORD result = err;
            if (op.cancelled.load(std::memory_order_acquire))
                result = ERROR_OPERATION_ABORTED;
            else if (
                err == 0 && (events & win_afd::events_for_wait(op.kind)) == 0)
                continue;
            op.waiting = false;
            // One dispatch runs one handler, as on the reactor
            // backends: the first wait is resumed here, and each
            // further one by a packet of its own.
            if (ready == nullptr)
            {
                op.store_result(0, result);
                ready = &op;
            }
            else
                sched_.on_completion(&op, result, 0);
        }

        // Before the resume: the coroutine may run for long, and
        // another thread serves the rest meanwhile.
        issue(st, keep);
    }

    if (ready == nullptr)
        return false;

    // The wait counted as work; no packet's dispatch finishes it.
    struct finish_on_exit
    {
        win_scheduler& sched;
        ~finish_on_exit()
        {
            sched.work_finished();
        }
    } finish{sched_};

    // Not under the lock: the resumed coroutine may start a wait on
    // this socket, and a handler waits for a stop callback that may be
    // inside cancel().
    ready->complete(&sched_, 0, 0);
    return true;
}

inline void
win_afd_poller::abandon(LPOVERLAPPED ov) noexcept
{
    auto& req         = *static_cast<win_afd_request*>(ov);
    win_afd_state& st = req.state;

    // Moved out first: the request lives in the socket it keeps.
    object_ref const keep = std::move(req.socket);

    bool pending[win_afd::wait_kinds]{};
    {
        std::lock_guard<win_mutex> lock(st.mutex);
        st.phase = win_afd_state::request_phase::idle;
        st.armed = 0;
        for (std::size_t k = 0; k != win_afd::wait_kinds; ++k)
            pending[k] = std::exchange(st.waits[k].waiting, false);
    }
    // Not under the lock: destroying a coroutine may close the socket.
    for (std::size_t k = 0; k != win_afd::wait_kinds; ++k)
        if (pending[k])
            st.waits[k].destroy();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_POLLER_HPP
