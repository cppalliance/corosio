//
// Copyright (c) 2026 Mohammad Nejati
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/wait_type.hpp>
#include <boost/corosio/detail/object_ref.hpp>
#include <boost/corosio/native/detail/iocp/win_mutex.hpp>
#include <boost/corosio/native/detail/iocp/win_overlapped_op.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/corosio/native/detail/iocp/win_windows.hpp>

#include <mswsock.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

#ifndef SIO_BSP_HANDLE_POLL
#define SIO_BSP_HANDLE_POLL 0x4800001D
#endif

#ifndef SIO_BASE_HANDLE
#define SIO_BASE_HANDLE 0x48000022
#endif

/* The poll request of the AFD driver, which is what Microsoft's Winsock
   provider is built on. It names a socket and the events of interest,
   is sent on a helper handle associated with the completion port, and
   completes there once one of the events has come.

   The request is not documented. The control code, the event bits and
   the structures are the ones libuv, wepoll and mio define.
*/

namespace boost::corosio::detail {

namespace win_afd {

using win_nt::io_status_block;
using win_nt::ntstatus;

inline constexpr ULONG ioctl_poll = 0x00012024;

inline constexpr ULONG poll_receive           = 0x0001;
inline constexpr ULONG poll_receive_expedited = 0x0002;
inline constexpr ULONG poll_send              = 0x0004;
inline constexpr ULONG poll_disconnect        = 0x0008;
inline constexpr ULONG poll_abort             = 0x0010;
inline constexpr ULONG poll_local_close       = 0x0020;
inline constexpr ULONG poll_accept            = 0x0080;
inline constexpr ULONG poll_connect_fail      = 0x0100;

inline constexpr ntstatus status_success = 0;
inline constexpr ULONG file_open         = 1;

/// Return true if a status has the error severity.
inline bool
is_error(ntstatus st) noexcept
{
    return (static_cast<ULONG>(st) >> 30) == 3;
}

struct poll_handle_info
{
    HANDLE Handle;
    ULONG Events;
    ntstatus Status;
};

struct poll_info
{
    LARGE_INTEGER Timeout;
    ULONG NumberOfHandles;
    ULONG Exclusive;
    poll_handle_info Handles[1];
};

struct object_attributes
{
    ULONG Length;
    HANDLE RootDirectory;
    win_nt::unicode_string* ObjectName;
    ULONG Attributes;
    void* SecurityDescriptor;
    void* SecurityQualityOfService;
};

using create_file_fn = ntstatus(NTAPI*)(
    HANDLE*,
    ACCESS_MASK,
    object_attributes*,
    io_status_block*,
    LARGE_INTEGER*,
    ULONG,
    ULONG,
    ULONG,
    ULONG,
    void*,
    ULONG);
using device_io_control_file_fn = ntstatus(NTAPI*)(
    HANDLE,
    HANDLE,
    void*,
    void*,
    io_status_block*,
    ULONG,
    void*,
    ULONG,
    void*,
    ULONG);
using status_to_dos_error_fn = ULONG(NTAPI*)(ntstatus);

inline create_file_fn
create_file() noexcept
{
    static create_file_fn const fn =
        win_nt::ntdll_proc<create_file_fn>("NtCreateFile");
    return fn;
}

inline device_io_control_file_fn
device_io_control_file() noexcept
{
    static device_io_control_file_fn const fn =
        win_nt::ntdll_proc<device_io_control_file_fn>("NtDeviceIoControlFile");
    return fn;
}

inline DWORD
status_to_error(ntstatus st) noexcept
{
    static status_to_dos_error_fn const fn =
        win_nt::ntdll_proc<status_to_dos_error_fn>("RtlNtStatusToDosError");
    DWORD const err = fn ? fn(st) : static_cast<DWORD>(ERROR_GEN_FAILURE);
    return err != 0 ? err : static_cast<DWORD>(ERROR_GEN_FAILURE);
}

/** Open a handle on the driver to issue poll requests on.

    @param err Receives the error when the handle could not be opened.

    @return The handle, or `nullptr`.
*/
inline HANDLE
open_helper(DWORD& err) noexcept
{
    auto const fn = create_file();
    if (!fn || !device_io_control_file())
    {
        err = ERROR_PROC_NOT_FOUND;
        return nullptr;
    }

    wchar_t path[] = L"\\Device\\Afd\\corosio";
    win_nt::unicode_string name;
    name.Length        = static_cast<USHORT>(sizeof(path) - sizeof(path[0]));
    name.MaximumLength = static_cast<USHORT>(sizeof(path));
    name.Buffer        = path;

    object_attributes attr{};
    attr.Length     = sizeof(attr);
    attr.ObjectName = &name;

    io_status_block iosb{};
    HANDLE h = nullptr;
    ntstatus const st =
        fn(&h, SYNCHRONIZE, &attr, &iosb, nullptr, 0,
           FILE_SHARE_READ | FILE_SHARE_WRITE, file_open, 0, nullptr, 0);
    if (st != status_success)
    {
        err = status_to_error(st);
        return nullptr;
    }
    return h;
}

/** Return the handle the driver knows a socket by.

    A layered service provider may hand the application a handle of its
    own. `SIO_BASE_HANDLE` asks for the one at the bottom, and a
    provider is not supposed to intercept it. Some do and fail it, so
    `SIO_BSP_HANDLE_POLL` is asked for the handle one layer down and
    the first question is put again from there.

    @param base Receives the base handle.

    @return 0, `WSAENOTSOCK` when `s` is not a socket, or
        `WSAEOPNOTSUPP` when its provider keeps the handle to itself.
*/
inline DWORD
base_socket(SOCKET s, SOCKET& base) noexcept
{
    for (;;)
    {
        base        = INVALID_SOCKET;
        DWORD bytes = 0;
        if (::WSAIoctl(
                s, SIO_BASE_HANDLE, nullptr, 0, &base, sizeof(base), &bytes,
                nullptr, nullptr) == 0 &&
            base != INVALID_SOCKET)
            return 0;

        if (::WSAGetLastError() == WSAENOTSOCK)
            return WSAENOTSOCK;

        base  = INVALID_SOCKET;
        bytes = 0;
        if (::WSAIoctl(
                s, SIO_BSP_HANDLE_POLL, nullptr, 0, &base, sizeof(base), &bytes,
                nullptr, nullptr) != 0 ||
            base == INVALID_SOCKET || base == s)
            return WSAEOPNOTSUPP;
        s = base;
    }
}

/// The number of wait kinds; each has a slot in a socket's state.
inline constexpr std::size_t wait_kinds = 3;

/// The slot of a wait kind.
inline std::size_t
wait_index(wait_type w) noexcept
{
    switch (w)
    {
    case wait_type::read:
        return 0;
    case wait_type::write:
        return 1;
    default:
        return 2;
    }
}

/// The events a wait asks the driver for.
inline ULONG
events_for_wait(wait_type w) noexcept
{
    // A failed connect is reported only to a request that asks for it,
    // and it has to end every kind of wait: a socket whose connect was
    // refused is neither readable nor writable afterwards.
    constexpr ULONG gone = poll_abort | poll_local_close | poll_connect_fail;
    switch (w)
    {
    case wait_type::read:
        return poll_receive | poll_accept | poll_disconnect | gone;
    // Not the peer's close: the socket stays writable after it, and a
    // full one whose peer only stopped sending has to keep waiting.
    case wait_type::write:
        return poll_send | gone;
    // Not the peer's close either: it is not an error, and the read
    // wait reports it.
    default:
        return poll_receive_expedited | gone;
    }
}

} // namespace win_afd

struct win_afd_state;

/** A readiness wait of a socket or an acceptor.

    Completion conveys an error_code only (no bytes_transferred).
*/
struct win_afd_wait_op : overlapped_op
{
    win_afd_state& state;
    wait_type const kind;

    /// Pending until the request's handler ends it (guarded by the
    /// state's mutex).
    bool waiting = false;

    static void do_complete(
        void* owner,
        scheduler_op* base,
        std::uint32_t bytes,
        std::uint32_t error);
    static void do_cancel_impl(overlapped_op* op) noexcept;

    win_afd_wait_op(win_afd_state& st, wait_type w) noexcept
        : overlapped_op(&do_complete)
        , state(st)
        , kind(w)
    {
        cancel_func_ = &do_cancel_impl;
    }
};

/** The request a socket has in the kernel on behalf of its waits.

    Not an overlapped_op: no coroutine waits for it. Its packet carries
    key_poll and goes to win_afd_poller::on_request.
*/
struct win_afd_request : OVERLAPPED
{
    win_afd_state& state;

    /// Keeps the socket while the request is in the kernel.
    object_ref socket;

    explicit win_afd_request(win_afd_state& st) noexcept
        : OVERLAPPED{}
        , state(st)
    {
    }
};

/** What a socket keeps for the readiness waits the driver serves.

    One wait of each kind may be pending, as on the reactor backends.
    The driver completes only the first of two requests that are
    pending through one socket handle, so the waits share one request
    that asks for the events of all of them.
*/
struct win_afd_state
{
    enum class request_phase : unsigned char
    {
        /// Not in the kernel.
        idle,
        pending,
        /// Cancelled, and its packet is still to come.
        cancelled
    };

    /// The handle requests are issued on; null until the first wait.
    std::atomic<HANDLE> helper{nullptr};

    /// Index of the helper's group in the poller.
    std::uint32_t group = 0;

    /// The driver's handle for the socket; looked up by the first wait.
    SOCKET base = INVALID_SOCKET;

    /** Guards everything below.

        It also keeps a cancel from running while the request is being
        issued. A cancel that catches the request inside the issuing
        call is lost, and no later cancel reaches the request: it stays
        pending until its socket closes.
    */
    win_mutex mutex;

    /// The wait of each kind, see win_afd::wait_index.
    win_afd_wait_op waits[win_afd::wait_kinds]{
        {*this, wait_type::read},
        {*this, wait_type::write},
        {*this, wait_type::error}};

    request_phase phase = request_phase::idle;

    /** The events the request may complete a wait for.

        What it asked for, or none once cancel_all() ran: it may have
        completed already, for a socket that closes before the next
        wait starts.
    */
    ULONG armed = 0;

    /** Events the driver does not report, in its terms.

        A local shutdown of the receive direction reads as the peer's
        close, one of the send direction as room to send, and both as
        an abort, which ends every wait. Cleared when the socket closes
        or is released.
    */
    ULONG local = 0;

    /// The request's input and output.
    win_afd::poll_info info{};

    win_afd_request request{*this};

    /// @param locking False for a context that only one thread uses.
    explicit win_afd_state(bool locking) noexcept
    {
        mutex.set_enabled(locking);
    }

    /// Return true if the socket has waited since it was opened.
    bool attached() const noexcept
    {
        return helper.load(std::memory_order_acquire) != nullptr;
    }

    /// Return true if a local shutdown already satisfies a wait of `w`
    /// (guarded by `mutex`).
    bool locally_ready(wait_type w) const noexcept
    {
        return (local & win_afd::events_for_wait(w)) != 0;
    }

    /// Forget the local shutdowns of a socket that is gone.
    void clear_local() noexcept
    {
        std::lock_guard<win_mutex> lock(mutex);
        local = 0;
    }

    /// Return the events the pending waits need (guarded by `mutex`).
    ULONG wanted() const noexcept
    {
        ULONG events = 0;
        for (auto const& op : waits)
            if (op.waiting)
                events |= win_afd::events_for_wait(op.kind);
        // Once this side stopped sending, the peer's close hangs the
        // socket up, which every wait has to see.
        if (events != 0 && (local & win_afd::poll_send) != 0)
            events |= win_afd::poll_disconnect;
        return events;
    }

    /// Return true if no wait holds a stop callback.
    bool quiescent() const noexcept
    {
        for (auto const& op : waits)
            if (op.stop_cb)
                return false;
        return true;
    }

    /** Cancel a wait whose cancelled flag is set.

        Nothing is completed here. The request's handler completes the
        wait, as the kernel's packet does for a cancelled read.
    */
    void cancel(win_afd_wait_op& op) noexcept
    {
        std::lock_guard<win_mutex> lock(mutex);
        // Not pending: start() finds the flag, or the wait is over.
        if (op.waiting)
            cancel_poll();
    }

    /// Cancel every wait, and what the request reports from here on.
    void cancel_all() noexcept
    {
        std::lock_guard<win_mutex> lock(mutex);
        // Also a wait that is not pending: it may be about to start,
        // or completed and not resumed yet.
        for (auto& op : waits)
            op.request_cancel();
        armed = 0;
        cancel_poll();
    }

    /// Cancel the request if it is in the kernel (`mutex` is held).
    void cancel_poll() noexcept
    {
        if (phase != request_phase::pending)
            return;
        // Issued on this helper: a close cancels before it detaches.
        ::CancelIoEx(helper.load(std::memory_order_relaxed), &request);
        phase = request_phase::cancelled;
    }
};

inline void
win_afd_wait_op::do_cancel_impl(overlapped_op* base) noexcept
{
    auto* op = static_cast<win_afd_wait_op*>(base);
    op->state.cancel(*op);
}

inline void
win_afd_wait_op::do_complete(
    void* owner,
    scheduler_op* base,
    std::uint32_t /*bytes*/,
    std::uint32_t /*error*/)
{
    auto* op = static_cast<win_afd_wait_op*>(base);

    if (!owner)
    {
        op->destroy_awaiting();
        return;
    }

    auto prevent_premature_destruction = std::move(op->object_ref_);
    op->invoke_handler();
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_AFD_HPP
