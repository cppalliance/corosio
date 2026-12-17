//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_URING_URING_MULTISHOT_ACCEPTOR_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_URING_URING_MULTISHOT_ACCEPTOR_HPP

#include <boost/corosio/native/detail/endpoint_convert.hpp>
#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/detail/platform.hpp>

#if BOOST_COROSIO_HAS_URING

#include <liburing.h>

#include <boost/corosio/detail/conditionally_enabled_mutex.hpp>
#include <boost/corosio/detail/intrusive.hpp>
#include <boost/corosio/native/detail/uring/uring_acceptor_ops.hpp>
#include <boost/corosio/native/detail/uring/uring_buffer.hpp>
#include <boost/corosio/native/detail/uring/uring_op.hpp>
#include <boost/corosio/native/detail/uring/uring_scheduler.hpp>
#include <boost/corosio/native/detail/uring/uring_socket_ops.hpp>
#include <boost/corosio/native/detail/make_err.hpp>
#include <boost/corosio/detail/native_handle.hpp>
#include <boost/corosio/io/io_object.hpp>

#include <atomic>
#include <cstdint>
#include <coroutine>
#include <mutex>
#include <stop_token>
#include <system_error>
#include <utility>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace boost::corosio::detail {

/** Check whether a descriptor is in the listening state.

    An arming refused with EINVAL on a listener is taken as the kernel
    lacking multishot accept; on any other socket it is an accept
    error. A query the platform refuses is treated as listening.

    @param fd The descriptor to probe.
    @return True unless the kernel positively reports a non-listener.
*/
inline bool
fd_is_listening(int fd) noexcept
{
    int accepting  = 0;
    socklen_t alen = sizeof(accepting);
    if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &alen) != 0)
        return true;
    return accepting != 0;
}

template<class Derived, class ImplBase, class Endpoint, class AcceptorService>
class uring_multishot_acceptor_base
    : public ImplBase
    , public intrusive_list<Derived>::node
{
protected:
    struct ready_fd_node : intrusive_list<ready_fd_node>::node
    {
        int fd = -1;
    };

    /** Pooled accept node: parked waiter and posted completion in one.

        A parked accept used to be a `waiter_node` whose fields were
        copied into a freshly allocated `uring_accept_op` at every
        completion boundary. The two had strictly sequential lifetimes
        (a waiter *becomes* a completion), so this node is both at
        once — the intrusive hook parks it in `waiters_`/`free_nodes_`
        and the inherited op posts it to the scheduler. Nodes recycle
        through the owning acceptor's `free_nodes_` via `dispose`, so
        steady-state accepts allocate nothing.

        The inherited `cancelled` flag is the claim token: delivery,
        arming-failure, and cancellation each claim the node with one
        `exchange`, and the loser leaves completion to the winner.
        Because the flag also decides how `do_handler` reports the
        completion, every claiming path stores the final status after
        `stop_cb.reset()` (which synchronizes with any in-flight
        canceller) and before posting.

        While in flight — parked or posted — the node holds an
        `object_ref` on its acceptor (the inherited `object_ref_`
        slot), so the impl cannot retire out from under `dispose`.
    */
    struct accept_node
        : uring_accept_op
        , intrusive_list<accept_node>::node
    {
        Derived* owner = nullptr;
        /// True once linked into `waiters_` (guarded by `mutex_`).
        /// The stop callback is armed before the node is queued, so
        /// cancel_waiter must not unlink a node it never queued.
        bool queued = false;
        /// A readiness wait rather than an accept: completion
        /// observes a pending connection without consuming it.
        bool peek = false;

        accept_node() noexcept
        {
            this->dispose = &recycle_thunk;
        }

        /// Claim the node for cancellation (the stop token fired);
        /// losing the exchange means a delivery already owns it.
        void on_cancel() noexcept override
        {
            if (this->cancelled.exchange(true, std::memory_order_acq_rel))
                return;
            owner->cancel_waiter(this);
        }

        static void recycle_thunk(uring_accept_op* op) noexcept
        {
            auto* n = static_cast<accept_node*>(op);
            n->owner->release_node(n);
        }
    };

    int fd_             = -1;
    mutable int family_ = AF_UNSPEC;
    uring_scheduler* sched_;
    /// Owning acceptor service; exposes the recycling pool to
    /// retire(). Not used for anything else — the service already
    /// drives shutdown/destroy from its own side.
    AcceptorService* acceptor_svc_;
    Endpoint local_endpoint_{};
    mutable conditionally_enabled_mutex mutex_;
    intrusive_list<ready_fd_node> ready_fds_;
    intrusive_list<accept_node> waiters_;
    /// Recycled accept nodes and ready-fd nodes (guarded by `mutex_`).
    /// Both survive impl recycling — the storage belongs to this impl
    /// and only the destructor frees it — so steady-state accepts
    /// allocate nothing.
    intrusive_list<accept_node> free_nodes_;
    intrusive_list<ready_fd_node> free_ready_;
    /// Single parked readiness wait (guarded by `mutex_`). A live
    /// arming drains the kernel queue as connections arrive, so a
    /// listener's readiness lives in `ready_fds_`, not in `poll()`;
    /// the wait arms if needed and completes on the next delivery.
    accept_node* read_wait_ = nullptr;
    /// Error-wait slot; read waits complete from the delivery queue.
    /// See wait().
    uring_wait_op wait_op_;
    /// Ended armings, kept for the next one (guarded by `mutex_`).
    /// Survives impl recycling like `free_nodes_`; entries hold no
    /// reference.
    intrusive_list<uring_multi_accept_op> free_ops_;
    /// The arming whose deliveries belong to this acceptor (guarded by
    /// `mutex_`). Identity only: the kernel owns the op and its
    /// reference. Never set while `closing_` is.
    uring_multi_accept_op* armed_ = nullptr;
    bool closing_ = false;
    /// Connections in `ready_fds_` (guarded by `mutex_`).
    std::size_t ready_count_ = 0;
    /// The live arming is being cancelled for reaching `max_ready`
    /// (guarded by `mutex_`); its `ECANCELED` is not an accept error.
    bool capped_ = false;
    /// The kernel refused multishot accept (guarded by `mutex_`).
    /// Survives impl recycling: the kernel does not change.
    bool single_shot_ = false;

    /// Connections taken ahead of any accept before the arming stops.
    /// Each one holds a descriptor, which the backlog would not.
    static constexpr std::size_t max_ready = 16;

private:
    // CRTP ctor private + Derived friended so the base cannot be
    // constructed except as a CRTP base of Derived
    // (clang-tidy bugprone-crtp-constructor-accessibility).
    friend Derived;
    uring_multishot_acceptor_base(
        AcceptorService& acceptor_svc, uring_scheduler& sched) noexcept
        : sched_(&sched)
        , acceptor_svc_(&acceptor_svc)
        , mutex_(!sched.scheduler_locking_disabled())
    {
    }

protected:
    /** Pop a recycled accept node, or allocate on the cold path.

        Resets every per-use field and arms the `object_ref` keepalive
        on this acceptor; the caller fills the request fields and
        either parks or posts the node. OOM on the cold path
        terminates, matching every other noexcept initiation path.
    */
    accept_node* acquire_node() noexcept
    {
        accept_node* n;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            n = free_nodes_.pop_front();
        }
        if (!n)
        {
            // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new) — noexcept initiation path: OOM => std::terminate is the intended behavior
            n = new accept_node();
        }
        n->owner       = static_cast<Derived*>(this);
        n->queued      = false;
        n->peek        = false;
        n->err         = 0;
        n->accepted_fd = -1;
        n->ec_out      = nullptr;
        n->peer        = nullptr;
        n->adopt_fn    = nullptr;
        n->cancelled.store(false, std::memory_order_relaxed);
        n->object_ref_ = detail::object_ref(this);
        return n;
    }

    /** Return a consumed node to the free list; `dispose` target.

        The keepalive is moved out first and dropped after the lock,
        so a final release (which may reenter this impl's retire())
        never runs under `mutex_`.
    */
    void release_node(accept_node* n) noexcept
    {
        auto keep = std::move(n->object_ref_);
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            free_nodes_.push_front(n);
        }
    }

    /// Pop a recycled ready-fd node, or allocate on the cold path.
    /// @pre `mutex_` is held.
    ready_fd_node* acquire_ready_locked() noexcept
    {
        if (auto* r = free_ready_.pop_front())
        {
            r->fd = -1;
            return r;
        }
        // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new) — CQE handler: noexcept, OOM => std::terminate is the intended behavior
        return new ready_fd_node{};
    }

    /// Queue a connection delivered with nobody to take it.
    /// @pre `mutex_` is held.
    void push_ready_locked(int fd) noexcept
    {
        auto* node = acquire_ready_locked();
        node->fd   = fd;
        ready_fds_.push_back(node);
        ++ready_count_;
    }

    /// Pop the oldest queued connection, or null. @pre `mutex_` is held.
    ready_fd_node* pop_ready_locked() noexcept
    {
        auto* r = ready_fds_.pop_front();
        if (r)
            --ready_count_;
        return r;
    }

    /// Hand the oldest queued connection to @p w, if there is one.
    /// @pre `mutex_` is held.
    bool take_ready_locked(accept_node* w) noexcept
    {
        auto* r = pop_ready_locked();
        if (!r)
            return false;
        w->adopt_fn    = &Derived::adopt_thunk;
        w->accepted_fd = r->fd;
        free_ready_.push_front(r);
        return true;
    }

    /// Move every queued connection to @p out. @pre `mutex_` is held.
    void take_ready_locked(intrusive_list<ready_fd_node>& out) noexcept
    {
        while (auto* r = ready_fds_.pop_front())
            out.push_back(r);
        ready_count_ = 0;
    }

public:
    /** Close and free every fd parked in `ready_fds_`.

        A multishot CQE can deliver a connection before any `accept()`
        is outstanding to claim it; that connection's fd (and tracking
        node) sits in `ready_fds_` until a later `accept()` consumes it
        or the acceptor goes away. Idempotent: safe to call from both
        `retire()` (recycling) and the destructor (pool-force-sweep
        backstop) — the second call always sees an empty list.
    */
    void drain_ready_fds() noexcept
    {
        intrusive_list<ready_fd_node> drained;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            take_ready_locked(drained);
        }
        discard_ready(drained);
    }

    /// Close each parked connection in @p stale and return its node
    /// to `free_ready_`. @pre `mutex_` is not held.
    void discard_ready(intrusive_list<ready_fd_node>& stale) noexcept
    {
        if (stale.empty())
            return;
        stale.for_each([](ready_fd_node* r) { ::close(r->fd); });
        conditionally_enabled_mutex::scoped_lock lk(mutex_);
        while (auto* r = stale.pop_front())
            free_ready_.push_front(r);
    }

    /** Recycle into the owning service's pool at zero references.

        No arming can be live here: an armed op holds a reference.
    */
    void retire() noexcept override
    {
        drain_ready_fds();
        acceptor_svc_->pool_.recycle(static_cast<Derived*>(this));
    }

    ~uring_multishot_acceptor_base() override
    {
        uring_multi_accept_op* arming;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            closing_ = true;
            arming   = std::exchange(armed_, nullptr);
        }
        if (fd_ >= 0)
        {
            sched_->flush_after_cancel(fd_, [&]() noexcept {
                if (arming)
                    sched_->cancel_op_locked(arming);
            });
            ::close(fd_);
            fd_ = -1;
        }

        // Backstop: retire() already drains this on the normal
        // recycle path. This call only does real work when this impl
        // is reached by the pool's unconditional force-sweep at
        // shutdown without ever going through retire() first.
        drain_ready_fds();

        // The recycled-node storage belongs to this impl and is only
        // freed here; in-flight nodes hold an object_ref on this impl,
        // so none can still be parked or posted once the count reached
        // zero (or the pool's force-sweep ran after scheduler drain).
        // An arming the kernel never returned is not in `free_ops_`
        // and is deliberately leaked: the ring may still write to it.
        while (auto* n = free_nodes_.pop_front())
            delete n;
        while (auto* r = free_ready_.pop_front())
            delete r;
        while (auto* op = free_ops_.pop_front())
            delete op;
    }

    Endpoint local_endpoint() const noexcept override
    {
        return local_endpoint_;
    }

    bool is_open() const noexcept override
    {
        return fd_ >= 0;
    }

    native_handle_type native_handle() const noexcept override
    {
        return fd_;
    }

    corosio::family family() const noexcept override
    {
        return to_family(native_family());
    }

    /// Return the acceptor's cached or probed native address family.
    int native_family() const noexcept
    {
        if (fd_ < 0)
            return AF_UNSPEC;
        if (family_ == AF_UNSPEC)
            family_ = socket_family(fd_);
        return family_;
    }

    /// Cache the native address family when known.
    void set_family(int family) noexcept
    {
        family_ = family;
    }

    native_handle_type release_socket() noexcept override
    {
        // Mirror the service close() path, except that the caller now
        // owns the fd.
        if (fd_ >= 0)
            flush_listener();
        int fd          = fd_;
        fd_             = -1;
        family_         = AF_UNSPEC;
        local_endpoint_ = Endpoint{};
        return fd;
    }

    /// Abort every operation and stop accepting, for service teardown.
    void abort_all() noexcept
    {
        auto* arming = drain_waiters_only();
        cancel_wait_op();
        if (arming)
            sched_->cancel_ops({arming});
    }

    /** Stop accepting and flush every SQE naming the listener.

        Disowns the arming and cancels it with the readiness wait, so
        the caller may then close or hand off the descriptor. The
        connections already taken from it are closed: they belong to
        the descriptor going away, not to whatever the acceptor opens
        next.

        @pre The descriptor is open.
    */
    void flush_listener() noexcept
    {
        auto* arming = drain_waiters_only();
        drain_ready_fds();
        cancel_wait_op();
        sched_->flush_after_cancel(fd_, [&]() noexcept {
            if (arming)
                sched_->cancel_op_locked(arming);
        });
    }

    /** Cancel the pending accepts and waits.

        The arming is left alone: the acceptor keeps listening, and a
        connection that arrives meanwhile waits for the next accept.
    */
    void cancel() noexcept override
    {
        intrusive_list<accept_node> claimed;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            // A waiter the stop callback already claimed belongs to it;
            // see fail_arm().
            intrusive_list<accept_node> keep;
            while (auto* w = waiters_.pop_front())
            {
                if (!w->cancelled.exchange(true, std::memory_order_acq_rel))
                    claimed.push_back(w);
                else
                    keep.push_back(w);
            }
            while (auto* w = keep.pop_front())
                waiters_.push_back(w);
            if (read_wait_ &&
                !read_wait_->cancelled.exchange(
                    true, std::memory_order_acq_rel))
            {
                claimed.push_back(read_wait_);
                read_wait_ = nullptr;
            }
        }
        while (auto* w = claimed.pop_front())
        {
            // The claim is also the completion status.
            w->stop_cb.reset();
            sched_->post_deferred(w);
        }
        cancel_wait_op();
    }

    std::coroutine_handle<> wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        wait_type w,
        std::stop_token token,
        std::error_code* ec) override
    {
        // Closed-object contract: complete with bad_file_descriptor
        // instead of parking a waiter no accept machinery will signal.
        if (fd_ < 0)
        {
            auto* op   = acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = EBADF;
            sched_->post(op);
            return std::noop_coroutine();
        }
        // A live arming drains the kernel queue as connections
        // arrive, so a poll on the listener would miss them; read
        // waits complete from the delivery queue.
        if (w == wait_type::read)
        {
            park_read_wait(std::move(cont), ex, token, ec);
            return std::noop_coroutine();
        }
        // Writability carries no meaning for a listening socket;
        // fail uniformly instead of never completing.
        if (w == wait_type::write)
        {
            auto* op   = acquire_node();
            op->cont   = std::move(cont);
            op->ex     = ex;
            op->ec_out = ec;
            op->err    = ENOTSUP;
            sched_->post(op);
            return std::noop_coroutine();
        }
        // Errors are not consumed by the accept machinery, so the
        // error wait still polls the descriptor.
        wait_op_.prepare(
            std::move(cont), ex, ec, fd_, sched_, detail::object_ref(this),
            POLLPRI | POLLERR | POLLHUP, token);
        sched_->work_started_for_io();
        if (wait_op_.cancelled.load(std::memory_order_acquire))
        {
            sched_->post_deferred(&wait_op_);
            return std::noop_coroutine();
        }
        uring_submit_op(*sched_, &wait_op_);
        return std::noop_coroutine();
    }

    /** Reset state for recycling.

        `close()`/`release_socket()` already drove fd_, local_endpoint_,
        and the waiter/ready-fd queues to empty before the refcount
        reached zero, so those are asserted rather than re-cleared.
        `closing_` is NOT reset by that close path (it is only ever
        cleared by a re-listen on a still-live acceptor, not by close)
        and must be explicitly reset here or the next session would see
        this impl as still shutting down.

        @pre refs_ == 0, fd closed, no op or waiter in flight.
    */
    void reuse() noexcept
    {
        BOOST_COROSIO_ASSERT(fd_ == -1);
        BOOST_COROSIO_ASSERT(local_endpoint_ == Endpoint{});
        BOOST_COROSIO_ASSERT(ready_fds_.empty());
        BOOST_COROSIO_ASSERT(waiters_.empty());
        BOOST_COROSIO_ASSERT(read_wait_ == nullptr);
        BOOST_COROSIO_ASSERT(!wait_op_.stop_cb);
        BOOST_COROSIO_ASSERT(armed_ == nullptr);
        family_  = AF_UNSPEC;
        closing_ = false;
    }

    /** Disown the arming and drain queued waiters with
        operation_aborted, without submitting a kernel cancel.

        Runs before the caller cancels the arming it returns: an arming
        admitted after this sees `closing_` and is refused, and the one
        admitted before it is already in the submission queue ahead of
        the cancel.

        @return The disowned arming, or null if none was live.
    */
    uring_multi_accept_op* drain_waiters_only() noexcept
    {
        intrusive_list<accept_node> drained;
        uring_multi_accept_op* arming;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            closing_ = true;
            arming   = std::exchange(armed_, nullptr);
            // Drain under the lock — the kernel cancel may not produce
            // a !more CQE before the fd is closed, so we can't rely on
            // on_accept_cqe_impl to surface operation_aborted.
            while (auto* w = waiters_.pop_front())
                drained.push_back(w);
            if (read_wait_)
            {
                drained.push_back(read_wait_);
                read_wait_ = nullptr;
            }
        }

        while (auto* w = drained.pop_front())
        {
            // reset() synchronizes with an in-flight canceller; after
            // it the stored status is ours to set.
            w->stop_cb.reset();
            w->cancelled.store(true, std::memory_order_release);
            sched_->post_deferred(w);
        }
        return arming;
    }

    /** Park a readiness wait, or complete it if a connection is
        already queued.

        A live arming consumes the kernel queue as connections arrive,
        so a poll on the listener would miss them; readiness is the
        impl's ready queue plus future deliveries, and a parked wait
        arms if no arming is live.
    */
    void park_read_wait(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token const& token,
        std::error_code* ec) noexcept
    {
        auto* w   = acquire_node();
        w->cont   = std::move(cont);
        w->ex     = ex;
        w->ec_out = ec;
        w->peek   = true;

        bool ready   = false;
        bool aborted = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (closing_)
            {
                aborted = true;
            }
            else if (!ready_fds_.empty())
            {
                ready = true;
            }
        }
        if (ready || aborted)
        {
            if (aborted)
                w->cancelled.store(true, std::memory_order_release);
            sched_->post(w);
            return;
        }

        // Same protocol as accept parking: arm the callback before
        // the node is visible and outside `mutex_` (a pre-stopped
        // token invokes the canceller synchronously, and the
        // canceller takes `mutex_`).
        w->start(token);

        // Once parked the node may complete and release the last
        // reference the caller's frame relied on.
        detail::object_ref keep(this);
        bool was_cancelled = false;
        bool parked        = false;
        bool arm           = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (w->cancelled.load(std::memory_order_acquire) || closing_)
            {
                was_cancelled = true;
            }
            else if (ready_fds_.empty())
            {
                w->queued = true;
                sched_->work_started();
                read_wait_ = w;
                parked     = true;
                arm        = armed_ == nullptr;
            }
            // else: a connection arrived while the callback was armed;
            // complete as ready below.
        }
        if (parked)
        {
            // Readiness here means a future delivery, so the wait
            // needs an arming to bring one.
            if (arm)
                start_multishot();
            return;
        }

        w->stop_cb.reset();
        w->cancelled.store(was_cancelled, std::memory_order_release);
        sched_->post(w);
    }

    std::error_code set_option(
        int level,
        int optname,
        void const* data,
        std::size_t size) noexcept override
    {
        if (fd_ < 0)
            return make_err(EBADF);
        if (::setsockopt(
                fd_, level, optname, reinterpret_cast<char const*>(data),
                static_cast<socklen_t>(size)) < 0)
            return make_err(errno);
        return {};
    }

    std::error_code
    get_option(int level, int optname, void* data, std::size_t* size)
        const noexcept override
    {
        if (fd_ < 0)
            return make_err(EBADF);
        socklen_t len = static_cast<socklen_t>(*size);
        if (::getsockopt(
                fd_, level, optname, reinterpret_cast<char*>(data), &len) < 0)
            return make_err(errno);
        *size = static_cast<std::size_t>(len);
        return {};
    }

    /** Take over an already-listening descriptor.

        Clears the shutdown latch a previous close or release left
        behind.

        @pre No arming is live and no connection is queued
            (`flush_listener` has run if the acceptor had a descriptor).

        @param fd The adopted descriptor.
    */
    void adopt_listening_fd(int fd) noexcept
    {
        conditionally_enabled_mutex::scoped_lock lk(mutex_);
        BOOST_COROSIO_ASSERT(armed_ == nullptr);
        BOOST_COROSIO_ASSERT(ready_fds_.empty());
        fd_      = fd;
        closing_ = false;
    }

    /// Clear the shutdown latch a previous close or release left behind.
    void prepare_listen() noexcept
    {
        conditionally_enabled_mutex::scoped_lock lk(mutex_);
        closing_ = false;
    }

    /** Arm an accept on the current descriptor.

        Called when an accept or wait parks with no arming live, so the
        kernel takes connections only while one is asked for. The op is
        handed to the kernel with a reference on this acceptor; the
        caller must hold one. Refused when closing or when an arming is
        already live.
    */
    void start_multishot() noexcept
    {
        uring_multi_accept_op* op;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            op = free_ops_.pop_front();
        }
        if (!op)
        {
            // NOLINTNEXTLINE(bugprone-unhandled-exception-at-new) — noexcept initiation path: OOM => std::terminate is the intended behavior
            op                = new uring_multi_accept_op();
            op->sched_        = sched_;
            op->acceptor_impl = this;
            op->on_cqe        = &uring_multishot_acceptor_base::on_accept_cqe;
            op->on_end        = &uring_multishot_acceptor_base::on_arming_end;
        }
        op->object_ref_ = detail::object_ref(this);
        submit_arming(op, [this, op]() noexcept {
            if (closing_ || armed_)
                return false;
            armed_        = op;
            op->listen_fd = fd_;
            return true;
        });
    }

    /** Report an arming that never reached the kernel.

        No CQE can arrive for an SQE the ring never took, so an accept
        parked on this acceptor would park for good. The error goes to
        whoever is parked, which is the same EAGAIN every other op
        reports when the SQ stays full; the next accept to park arms
        again.

        @param err The code to report to the accepts this arming can no
            longer serve.
    */
    void fail_arm(int err) noexcept
    {
        intrusive_list<accept_node> claimed;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            // Claim each waiter the way a delivery does. One the
            // canceller already claimed belongs to it: cancel_waiter
            // is waiting on this mutex to unlink the node itself, so
            // it has to still be in the list when it gets in.
            intrusive_list<accept_node> keep;
            while (auto* w = waiters_.pop_front())
            {
                if (!w->cancelled.exchange(true, std::memory_order_acq_rel))
                    claimed.push_back(w);
                else
                    keep.push_back(w);
            }
            while (auto* w = keep.pop_front())
                waiters_.push_back(w);
            if (read_wait_ &&
                !read_wait_->cancelled.exchange(
                    true, std::memory_order_acq_rel))
            {
                claimed.push_back(read_wait_);
                read_wait_ = nullptr;
            }
        }

        while (auto* w = claimed.pop_front())
        {
            // The exchange above was a claim, not the completion
            // status: after reset() quiesces the canceller, restore
            // the flag so the handler reports `err`, not canceled.
            w->stop_cb.reset();
            w->err = err;
            w->cancelled.store(false, std::memory_order_release);
            sched_->post_deferred(w);
        }
    }

    /// Complete inline when a connection is already ready and budget
    /// allows, otherwise post or park a waiter node.
    std::coroutine_handle<> dispatch_or_queue(
        capy::coro_chain&& cont,
        capy::executor_ref ex,
        std::stop_token const& token,
        std::error_code* ec,
        io_object::implementation* peer)
    {
        bool const stop_now = token.stop_possible() && token.stop_requested();
        if (stop_now)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (ec)
                    *ec = capy::error::canceled;
                return dispatch_coro(ex, std::move(cont));
            }
            auto* w   = acquire_node();
            w->cont   = std::move(cont);
            w->ex     = ex;
            w->ec_out = ec;
            w->cancelled.store(true, std::memory_order_release);
            sched_->post(w);
            return std::noop_coroutine();
        }

        // Connections already taken are older than any still in the
        // backlog. While an arming is live a direct accept would only
        // find the backlog empty.
        int ready_fd = -1;
        bool armed   = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (auto* r = pop_ready_locked())
            {
                ready_fd = r->fd;
                free_ready_.push_front(r);
            }
            else
            {
                // A capped arming is ending and leaves the backlog alone.
                armed = armed_ != nullptr && !capped_;
            }
        }

        int accept_err = 0;
        if (ready_fd < 0 && !armed)
        {
            do
            {
                ready_fd = ::accept4(
                    fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            }
            while (ready_fd < 0 && errno == EINTR);
            if (ready_fd < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                accept_err = errno;
        }

        if (ready_fd >= 0 || accept_err != 0)
        {
            if (sched_->try_consume_inline_budget())
            {
                if (accept_err != 0)
                {
                    if (ec)
                        *ec = make_err(accept_err);
                }
                else
                {
                    if (peer)
                        Derived::adopt_thunk(peer, ready_fd);
                    else
                        ::close(ready_fd);
                    if (ec)
                        *ec = {};
                }
                return dispatch_coro(ex, std::move(cont));
            }

            auto* w   = acquire_node();
            w->cont   = std::move(cont);
            w->ex     = ex;
            w->ec_out = ec;
            w->peer   = peer;
            if (accept_err != 0)
            {
                w->err = accept_err;
            }
            else
            {
                w->adopt_fn    = &Derived::adopt_thunk;
                w->accepted_fd = ready_fd;
            }
            sched_->post(w);
            return std::noop_coroutine();
        }

        auto* w   = acquire_node();
        w->cont   = std::move(cont);
        w->ex     = ex;
        w->ec_out = ec;
        w->peer   = peer;

        // Arm the stop callback before the node is visible in
        // `waiters_` and outside `mutex_`: an already-stopped token
        // invokes the canceller synchronously from emplace, and
        // cancel_waiter takes `mutex_` (self-deadlock if held).
        // Arming pre-queue also keeps the CQE handler from claiming
        // a node whose callback is not yet constructed.
        w->start(token);

        // Once parked the node may complete and release the last
        // reference the caller's frame relied on.
        detail::object_ref keep(this);
        bool was_cancelled = false;
        bool parked        = false;
        bool arm           = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (w->cancelled.load(std::memory_order_acquire) || closing_)
            {
                // Canceller already fired (pre-stopped token), or the
                // acceptor began closing before we parked; complete
                // here rather than stranding the waiter.
                was_cancelled = true;
            }
            else if (!take_ready_locked(w))
            {
                w->queued = true;
                sched_->work_started();
                waiters_.push_back(w);
                parked = true;
                arm    = armed_ == nullptr;
            }
            // else: a connection arrived while the callback was armed;
            // it is preferred over parking the waiter behind it.
        }
        if (parked)
        {
            // Nothing delivers to a parked accept but an arming.
            if (arm)
                start_multishot();
            return std::noop_coroutine();
        }

        w->stop_cb.reset();
        w->cancelled.store(was_cancelled, std::memory_order_release);
        sched_->post(w);
        return std::noop_coroutine();
    }

    void cancel_waiter(accept_node* w) noexcept
    {
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (closing_)
                return; // drain_waiters_only will complete with closing_ set
            if (!w->queued)
                return; // not queued yet; the parking path observes
                        // `cancelled` and completes the node
            if (w->peek)
            {
                if (read_wait_ != w)
                    return; // already claimed by a delivery
                read_wait_ = nullptr;
            }
            else
            {
                waiters_.remove(w);
            }
            sched_->cancel_posting_begin();
        }
        // `cancelled` is already true (the claim that routed here);
        // that is also the completion status, so post as-is. The node's
        // stop_cb is still engaged — do_handler resets it, and running
        // that reset from the handler thread while this callback
        // returns is the stop_callback destructor's documented
        // wait-or-self case.
        sched_->post_deferred(w);
        sched_->cancel_posting_end();
    }

private:
    /// Cancel this acceptor's readiness wait, if one is in flight.
    void cancel_wait_op() noexcept
    {
        wait_op_.request_cancel();
        if (fd_ >= 0)
            sched_->cancel_ops({&wait_op_});
    }

    /** Submit @p op as the live arming, or recycle it.

        @param admit Runs under `mutex_`, itself under the ring mutex;
            claims `armed_` for @p op and returns true, or returns
            false to refuse.
    */
    template<class Admit>
    void submit_arming(uring_multi_accept_op* op, Admit admit) noexcept
    {
        op->res = 0;
        // Deliberately no work_started(): the arming is an internal
        // mechanism; user-visible work is tracked per accept.
        // Once submitted, a re-arm's only reference to this acceptor
        // is the op's, which the kernel may already have ended, so
        // the arming's state is set while admission holds the lock.
        auto r = uring_try_submit_op_if(*sched_, op, [&]() noexcept {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            if (!admit())
                return false;
            capped_       = false;
            op->multishot = !single_shot_;
            return true;
        });
        if (r == uring_guarded_submit::submitted)
            return;
        if (r == uring_guarded_submit::sq_full)
        {
            {
                conditionally_enabled_mutex::scoped_lock lk(mutex_);
                if (armed_ == op)
                    armed_ = nullptr;
            }
            fail_arm(EAGAIN);
        }
        recycle_arming(op);
    }

    /// Return an ended arming to `free_ops_`, then drop its reference,
    /// which may retire this impl, after the lock.
    void recycle_arming(uring_multi_accept_op* op) noexcept
    {
        auto keep = std::move(op->object_ref_);
        conditionally_enabled_mutex::scoped_lock lk(mutex_);
        free_ops_.push_front(op);
    }

    static void on_accept_cqe(
        void* self_ptr,
        uring_multi_accept_op* op,
        int new_fd,
        int err,
        bool more) noexcept
    {
        static_cast<Derived*>(self_ptr)->on_accept_cqe_impl(
            op, new_fd, err, more);
    }

    static void
    on_arming_end(void* self_ptr, uring_multi_accept_op* op, bool live) noexcept
    {
        auto* self = static_cast<Derived*>(self_ptr);
        bool rearm = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(self->mutex_);
            if (self->armed_ == op)
            {
                // Only an accept or wait still parked renews the
                // arming; the next one to park arms otherwise. Each
                // error that ends an arming is delivered to a parked
                // accept, so a failure the kernel repeats at once
                // cannot outlast them.
                rearm = live && !self->closing_ &&
                    (!self->waiters_.empty() || self->read_wait_);
                if (!rearm)
                    self->armed_ = nullptr;
            }
        }
        if (rearm)
        {
            self->submit_arming(op, [self, op]() noexcept {
                return self->armed_ == op && !self->closing_;
            });
            return;
        }
        self->recycle_arming(op);
    }

protected:
    void on_accept_cqe_impl(
        uring_multi_accept_op* op, int new_fd, int err, bool more) noexcept
    {
        // A kernel that predates multishot accept refuses the arming
        // with EINVAL, which a listener cannot otherwise produce.
        bool const refused = err == EINVAL && !more && op->multishot &&
            fd_is_listening(op->listen_fd);

        accept_node* matched      = nullptr;
        accept_node* claimed_peek = nullptr;
        intrusive_list<accept_node> closing_waiters;
        bool cap = false;
        {
            conditionally_enabled_mutex::scoped_lock lk(mutex_);
            // A disowned arming's deliveries belong to a descriptor
            // this acceptor no longer has.
            bool const stale = (op != armed_);
            if (!stale && (refused || (err == ECANCELED && capped_)))
            {
                // Neither is an accept failing: the arming ends, and a
                // parked accept renews it.
                if (refused)
                    single_shot_ = true;
                err = 0;
            }
            bool const event = new_fd >= 0 || err != 0;
            if (!stale && event && read_wait_ &&
                !read_wait_->cancelled.exchange(
                    true, std::memory_order_acq_rel))
            {
                // A parked readiness wait observes the delivery
                // without consuming it; the connection still flows
                // to a waiter or the ready queue below. An error
                // completes it too: the next accept reports it.
                claimed_peek = read_wait_;
                read_wait_   = nullptr;
            }
            if (stale)
            {
                if (new_fd >= 0)
                    ::close(new_fd);
                if (!more && closing_)
                {
                    // Collect waiters to drain after the lock is released.
                    while (auto* w = waiters_.pop_front())
                        closing_waiters.push_back(w);
                }
            }
            else if (event && !waiters_.empty())
            {
                // Walk waiters_ to claim the first unclaimed waiter.
                // Cancelled waiters remain in waiters_ until
                // cancel_waiter removes and dispatches them.
                waiters_.for_each([&](accept_node* w) {
                    if (!matched &&
                        !w->cancelled.exchange(
                            true, std::memory_order_acq_rel))
                    {
                        matched = w;
                    }
                });
                if (matched)
                {
                    waiters_.remove(matched);
                }
                else if (new_fd >= 0)
                {
                    push_ready_locked(new_fd);
                }
            }
            else if (new_fd >= 0)
            {
                push_ready_locked(new_fd);
            }
            if (!stale && more && !capped_ && ready_count_ >= max_ready)
            {
                capped_ = true;
                cap     = true;
            }
        }

        if (cap)
            sched_->cancel_op_reaping_locked(op);

        // Each claim's exchange set `cancelled`; after reset() has
        // quiesced any in-flight canceller, restore the flag to the
        // real completion status before posting.
        if (claimed_peek)
        {
            claimed_peek->stop_cb.reset();
            claimed_peek->cancelled.store(false, std::memory_order_release);
            sched_->post_deferred(claimed_peek);
        }

        if (matched)
        {
            matched->stop_cb.reset();
            matched->adopt_fn = &Derived::adopt_thunk;
            if (err)
            {
                matched->err = err;
            }
            else if (new_fd >= 0)
            {
                matched->accepted_fd = new_fd;
            }
            matched->cancelled.store(false, std::memory_order_release);
            sched_->post_deferred(matched);
        }

        while (auto* w = closing_waiters.pop_front())
        {
            w->stop_cb.reset();
            w->cancelled.store(true, std::memory_order_release);
            sched_->post_deferred(w);
        }
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_HAS_URING

#endif // BOOST_COROSIO_NATIVE_DETAIL_URING_URING_MULTISHOT_ACCEPTOR_HPP
