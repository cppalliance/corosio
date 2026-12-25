//
// Copyright (c) 2026 Mohammad Nejati
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_PACKET_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_PACKET_HPP

#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_IOCP

#include <boost/corosio/native/detail/iocp/win_completion_key.hpp>
#include <boost/corosio/native/detail/iocp/win_timers.hpp>
#include <boost/corosio/native/detail/iocp/win_validate_handle.hpp>
#include <boost/corosio/native/detail/iocp/win_windows.hpp>

namespace boost::corosio::detail {

/** Timer wakeups delivered by the completion port itself.

    A wait completion packet ties the waitable timer to the port: when
    the timer fires, the kernel queues a key_timer packet. Delivery
    detaches the packet, so the thread that dequeues it attaches it
    again; setting the timer leaves it attached.
*/
class win_timers_packet final : public win_timers
{
    using create_fn    = win_nt::ntstatus(NTAPI*)(HANDLE*, ACCESS_MASK, void*);
    using associate_fn = win_nt::ntstatus(NTAPI*)(
        HANDLE packet,
        HANDLE port,
        HANDLE target,
        void* key,
        void* apc,
        win_nt::ntstatus status,
        ULONG_PTR information,
        BOOLEAN* already_signaled);
    using cancel_fn = win_nt::ntstatus(NTAPI*)(HANDLE, BOOLEAN);

    void* iocp_;
    void* waitable_timer_   = nullptr;
    void* packet_           = nullptr;
    associate_fn associate_ = nullptr;
    cancel_fn cancel_       = nullptr;

public:
    win_timers_packet(
        void* iocp_handle, std::atomic<long>* dispatch_required) noexcept;
    ~win_timers_packet();

    win_timers_packet(win_timers_packet const&)            = delete;
    win_timers_packet& operator=(win_timers_packet const&) = delete;

    bool start() override;
    void stop() override;
    void update_timeout(time_point next_expiry) override;
    DWORD on_packet() noexcept override;

private:
    DWORD associate() noexcept;
};

inline win_timers_packet::win_timers_packet(
    void* iocp_handle, std::atomic<long>* dispatch_required) noexcept
    : win_timers(dispatch_required)
    , iocp_(iocp_handle)
{
}

inline win_timers_packet::~win_timers_packet()
{
    stop();
    if (packet_)
        ::CloseHandle(packet_);
    if (waitable_timer_)
        ::CloseHandle(waitable_timer_);
}

inline bool
win_timers_packet::start()
{
    auto const create =
        win_nt::ntdll_proc<create_fn>("NtCreateWaitCompletionPacket");
    associate_ =
        win_nt::ntdll_proc<associate_fn>("NtAssociateWaitCompletionPacket");
    cancel_ = win_nt::ntdll_proc<cancel_fn>("NtCancelWaitCompletionPacket");
    if (!create || !associate_ || !cancel_)
        return false;

    waitable_timer_ = create_waitable_timer();
    if (!waitable_timer_)
        return false;
    if (create(&packet_, MAXIMUM_ALLOWED, nullptr) != 0)
        packet_ = nullptr;
    if (packet_ && associate() == 0)
        return true;

    if (packet_)
        ::CloseHandle(packet_);
    ::CloseHandle(waitable_timer_);
    packet_         = nullptr;
    waitable_timer_ = nullptr;
    return false;
}

inline void
win_timers_packet::stop()
{
    // Also takes a packet already queued out of the port.
    if (packet_)
        cancel_(packet_, TRUE);
}

inline void
win_timers_packet::update_timeout(time_point next_expiry)
{
    if (waitable_timer_)
        set_waitable_timer(waitable_timer_, next_expiry);
}

inline DWORD
win_timers_packet::on_packet() noexcept
{
    dispatch_required_->store(1, std::memory_order_release);
    // A timer that fired while the packet was detached is still
    // signalled, and attaching to a signalled timer queues the packet
    // at once, so no expiry is lost in between.
    return associate();
}

inline DWORD
win_timers_packet::associate() noexcept
{
    BOOLEAN signaled = FALSE;
    auto const st    = associate_(
        packet_, iocp_, waitable_timer_,
        reinterpret_cast<void*>(static_cast<ULONG_PTR>(key_timer)), nullptr, 0,
        0, &signaled);
    return st == 0 ? 0 : win_nt::status_to_error(st);
}

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_IOCP

#endif // BOOST_COROSIO_NATIVE_DETAIL_IOCP_WIN_TIMERS_PACKET_HPP
