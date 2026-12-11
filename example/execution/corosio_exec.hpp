//
// Copyright (c) 2026 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_EXAMPLE_EXECUTION_COROSIO_EXEC_HPP
#define BOOST_COROSIO_EXAMPLE_EXECUTION_COROSIO_EXEC_HPP

#include <boost/corosio/io_context.hpp>
#include <boost/corosio/resolver.hpp>
#include <boost/corosio/tcp_acceptor.hpp>
#include <boost/corosio/tcp_socket.hpp>
#include <boost/corosio/delay.hpp>
#include <boost/corosio/timeout.hpp>

#include <boost/capy/buffers.hpp>
#include <boost/capy/concept/context_awaitable.hpp>
#include <boost/capy/concept/context_runnable.hpp>
#include <boost/capy/concept/executor.hpp>
#include <boost/capy/cond.hpp>
#include <boost/capy/detail/await_suspend_helper.hpp>
#include <boost/capy/error.hpp>
#include <boost/capy/ex/await_context.hpp>
#include <boost/capy/ex/coro_chain.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/ex/executor_ref.hpp>
#include <boost/capy/ex/root_promise_base.hpp>
#include <boost/capy/ex/work.hpp>
#include <boost/capy/ex/work_guard.hpp>
#include <boost/capy/results.hpp>

#include <exec/completion_signatures.hpp>
#include <exec/repeat_until.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#if defined(__has_include)
# if __has_include(<exec/get_frame_allocator.hpp>)
#  include <exec/get_frame_allocator.hpp>
#  define BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR 1
# elif __has_include(<exec/function.hpp>)
#  include <exec/function.hpp>
#  define BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR 1
# endif
#endif
#ifndef BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR
# define BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR 0
#endif

#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory_resource>
#include <new>
#include <optional>
#include <source_location>
#include <stop_token>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace corosio_exec {

namespace corosio = boost::corosio;
namespace capy = boost::capy;
namespace ex = stdexec;

// Active invariant check that remains enabled even when NDEBUG is defined.
inline void check(
    bool cond,
    std::source_location loc = std::source_location::current()) noexcept
{
    if(!cond)
    {
        std::cerr << loc.file_name() << ':' << loc.line()
                  << ": corosio_exec::check failed\n";
        std::abort();
    }
}

// In-place deferred storage for immovable std::execution operation states.
template<class T>
class lazy_op
{
    union
    {
        char dummy_;
        T value_;
    };
    bool engaged_ = false;

public:
    lazy_op() noexcept
        : dummy_{}
    {
    }

    ~lazy_op()
    {
        reset();
    }

    lazy_op(lazy_op const&) = delete;
    lazy_op& operator=(lazy_op const&) = delete;
    lazy_op(lazy_op&&) = delete;
    lazy_op& operator=(lazy_op&&) = delete;

    template<class Fn>
    T& emplace_from(Fn&& fn)
    {
        reset();
        ::new (static_cast<void*>(&value_)) T(std::forward<Fn>(fn)());
        engaged_ = true;
        return value_;
    }

    void reset() noexcept
    {
        if(engaged_)
        {
            value_.~T();
            engaged_ = false;
        }
    }

    explicit operator bool() const noexcept
    {
        return engaged_;
    }

    T& operator*() noexcept
    {
        return value_;
    }

    T* operator->() noexcept
    {
        return &value_;
    }
};

// Counting std::pmr::memory_resource for tracking allocator usage and leaks.
struct tracking_memory_resource final : std::pmr::memory_resource
{
    std::pmr::memory_resource* upstream_ = std::pmr::new_delete_resource();
    std::atomic<std::size_t> allocs{0};
    std::atomic<std::size_t> deallocs{0};
    std::atomic<std::size_t> live_blocks{0};
    std::atomic<std::size_t> live_bytes{0};
    std::atomic<std::size_t> peak_bytes{0};

    explicit tracking_memory_resource(
        std::pmr::memory_resource* upstream = std::pmr::new_delete_resource()) noexcept
        : upstream_(upstream)
    {
    }

protected:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        void* p = upstream_->allocate(bytes, alignment);
        allocs.fetch_add(1, std::memory_order_relaxed);
        live_blocks.fetch_add(1, std::memory_order_relaxed);
        auto cur = live_bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        auto prev = peak_bytes.load(std::memory_order_relaxed);
        while(cur > prev &&
              !peak_bytes.compare_exchange_weak(
                  prev, cur, std::memory_order_relaxed))
        {
        }
        return p;
    }

    void do_deallocate(
        void* p, std::size_t bytes, std::size_t alignment) override
    {
        upstream_->deallocate(p, bytes, alignment);
        deallocs.fetch_add(1, std::memory_order_relaxed);
        live_blocks.fetch_sub(1, std::memory_order_relaxed);
        live_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }

    bool do_is_equal(std::pmr::memory_resource const& other) const noexcept override
    {
        return this == &other;
    }
};

// ---------------------------------------------------------------------------
// Member-only forwarding query for obtaining a Capy executor
// ---------------------------------------------------------------------------

struct get_context_executor_t
{
    static consteval auto query(ex::forwarding_query_t) noexcept -> bool
    {
        return true;
    }

    template<class Env>
        requires requires(Env const& env) {
            env.query(std::declval<get_context_executor_t const&>());
        }
    auto operator()(Env const& env) const noexcept
    {
        return env.query(*this);
    }
};

inline constexpr get_context_executor_t get_context_executor{};

// Stores the executor by value so passing a temporary such as
// ioc.get_executor() cannot dangle.
template<capy::Executor Ex = corosio::io_context::executor_type>
struct context_sender_env
{
    Ex context_executor{};
    std::stop_token stop_token{};

    auto query(get_context_executor_t const&) const noexcept
        -> Ex const&
    {
        return context_executor;
    }

    auto query(ex::get_stop_token_t const&) const noexcept
        -> std::stop_token
    {
        return stop_token;
    }
};

template<capy::Executor Ex>
context_sender_env(Ex, std::stop_token = {}) -> context_sender_env<Ex>;

// ---------------------------------------------------------------------------
// io_scheduler: zero-allocation std::execution scheduler on corosio::io_context
// ---------------------------------------------------------------------------

class io_scheduler
{
    corosio::io_context* ctx_ = nullptr;

    template<class Receiver>
    struct schedule_op final : capy::work_node
    {
        using operation_state_concept = ex::operation_state_t;

        corosio::io_context::executor_type ex_;
        Receiver rcvr_;

        schedule_op(
            corosio::io_context::executor_type ex,
            Receiver rcvr) noexcept
            : capy::work_node{&do_resume, &do_destroy, nullptr}
            , ex_(ex)
            , rcvr_(std::move(rcvr))
        {
        }

        schedule_op(schedule_op const&) = delete;
        schedule_op& operator=(schedule_op const&) = delete;
        schedule_op(schedule_op&&) = delete;
        schedule_op& operator=(schedule_op&&) = delete;

        static void do_resume(capy::work_node* p) noexcept
        {
            auto* self = static_cast<schedule_op*>(p);
            auto st = ex::get_stop_token(ex::get_env(self->rcvr_));
            if constexpr (!ex::unstoppable_token<decltype(st)>)
            {
                if(st.stop_requested())
                {
                    ex::set_stopped(std::move(self->rcvr_));
                    return;
                }
            }
            ex::set_value(std::move(self->rcvr_));
        }

        static void do_destroy(capy::work_node* p) noexcept
        {
            auto* self = static_cast<schedule_op*>(p);
            ex::set_stopped(std::move(self->rcvr_));
        }

        void start() noexcept
        {
            auto st = ex::get_stop_token(ex::get_env(rcvr_));
            if constexpr (!ex::unstoppable_token<decltype(st)>)
            {
                if(st.stop_requested())
                {
                    ex::set_stopped(std::move(rcvr_));
                    return;
                }
            }

            capy::work_item w{this};
            try
            {
                ex_.post(std::move(w));
            }
            catch(...)
            {
                // If post() took ownership before throwing (such as IOCP
                // post_deferred allocating fallback), ~work_item already
                // delivered set_stopped() and may have destroyed *this.
                if(w)
                {
                    std::ignore = w.release();
                    ex::set_error(std::move(rcvr_), std::current_exception());
                }
            }
        }
    };

    struct schedule_sender
    {
        using sender_concept = ex::sender_t;

        corosio::io_context* ctx_;

        struct env_t
        {
            corosio::io_context* ctx_;

            auto query(
                ex::get_completion_scheduler_t<ex::set_value_t> const&)
                const noexcept -> io_scheduler
            {
                return io_scheduler{ctx_};
            }
        };

        env_t get_env() const noexcept
        {
            return {ctx_};
        }

        template<class Sndr, class... Env>
        static consteval auto get_completion_signatures() noexcept
        {
            return ex::completion_signatures<
                ex::set_value_t(),
                ex::set_error_t(std::exception_ptr),
                ex::set_stopped_t()>{};
        }

        template<class Receiver>
        auto connect(Receiver rcvr) const noexcept
            -> schedule_op<Receiver>
        {
            return schedule_op<Receiver>{
                ctx_->get_executor(), std::move(rcvr)};
        }
    };

public:
    using scheduler_concept = ex::scheduler_t;

    io_scheduler() = default;

    explicit io_scheduler(corosio::io_context& ctx) noexcept
        : ctx_(&ctx)
    {
    }

    explicit io_scheduler(corosio::io_context* ctx) noexcept
        : ctx_(ctx)
    {
    }

    corosio::io_context& context() const noexcept
    {
        return *ctx_;
    }

    schedule_sender schedule() const noexcept
    {
        return schedule_sender{ctx_};
    }

    auto query(get_context_executor_t const&) const noexcept
        -> corosio::io_context::executor_type
    {
        return ctx_->get_executor();
    }

    bool operator==(io_scheduler const&) const noexcept = default;
};

static_assert(ex::scheduler<io_scheduler>);

// ---------------------------------------------------------------------------
// Traits and bridges for ContextAwaitable <-> std::execution sender
// ---------------------------------------------------------------------------

namespace detail {

template<class T, class = void>
struct has_tuple_protocol : std::false_type {};

template<class T>
struct has_tuple_protocol<
    T,
    std::void_t<typename std::tuple_size<T>::type>>
    : std::bool_constant<(std::tuple_size<T>::value > 0)> {};

template<class T, bool = has_tuple_protocol<T>::value>
struct is_ec_outcome : std::is_same<T, std::error_code> {};

template<class T>
struct is_ec_outcome<T, true>
    : std::bool_constant<
          std::tuple_size_v<T> == 1 &&
          std::is_same_v<std::tuple_element_t<0, T>, std::error_code>> {};

template<class T>
inline constexpr bool is_ec_outcome_v = is_ec_outcome<T>::value;

template<class T, bool = has_tuple_protocol<T>::value>
struct is_compound_ec_result : std::false_type {};

template<class T>
struct is_compound_ec_result<T, true>
    : std::bool_constant<
          std::tuple_size_v<T> >= 2 &&
          std::is_same_v<std::tuple_element_t<0, T>, std::error_code>> {};

template<class T>
inline constexpr bool is_compound_ec_result_v =
    is_compound_ec_result<T>::value;

template<class... A, class... B>
auto concat_sigs(
    ex::completion_signatures<A...>,
    ex::completion_signatures<B...>)
    -> ex::completion_signatures<A..., B...>;

template<class Aw, bool ExtraCanThrow = false>
auto make_sigs()
{
    using A = std::decay_t<Aw>;
    using R = capy::awaitable_result_t<A>;

    static_assert(
        !is_compound_ec_result_v<R>,
        "ContextAwaitables whose result destructures into (error_code, ...) "
        "cannot split channels automatically without risking partial-success "
        "data loss. Use async_read_some / async_write_some / async_resolve, "
        "as_results_sender, or wrap in capy::task<std::error_code>.");

    constexpr bool nothrow_resume =
        noexcept(std::declval<A&>().await_ready()) &&
        noexcept(capy::detail::call_await_suspend(
            std::declval<A*>(),
            std::coroutine_handle<>{},
            static_cast<capy::await_context const*>(nullptr))) &&
        noexcept(std::declval<A&>().await_resume()) &&
        !ExtraCanThrow;

    auto base = [] {
        if constexpr (std::is_void_v<R>)
            return ex::completion_signatures<ex::set_value_t()>{};
        else if constexpr (is_ec_outcome_v<R>)
            return ex::completion_signatures<
                ex::set_value_t(),
                ex::set_error_t(std::error_code)>{};
        else
            return ex::completion_signatures<ex::set_value_t(R)>{};
    }();

    auto tail = [] {
        if constexpr (nothrow_resume)
            return ex::completion_signatures<ex::set_stopped_t()>{};
        else
            return ex::completion_signatures<
                ex::set_error_t(std::exception_ptr),
                ex::set_stopped_t()>{};
    }();

    return decltype(concat_sigs(base, tail)){};
}

template<class Env, class = void>
struct env_stop_token
{
    using type = ex::never_stop_token;
};

template<class Env>
struct env_stop_token<
    Env,
    std::void_t<decltype(
        std::declval<Env const&>().query(ex::get_stop_token_t{}))>>
{
    using type = std::remove_cvref_t<decltype(
        std::declval<Env const&>().query(ex::get_stop_token_t{}))>;
};

template<class T>
struct is_polymorphic_allocator : std::false_type {};

template<class T>
struct is_polymorphic_allocator<std::pmr::polymorphic_allocator<T>>
    : std::true_type {};

// Fallback Capy Executor adapter for foreign std::execution schedulers
// (such as stdexec::sync_wait's run_loop or exec::static_thread_pool).
// Uses direct ex::connect/start with zero start_detached fire-and-forget.
template<class Sched>
class scheduler_executor
{
    Sched sched_;

    struct holder;

    struct resume_receiver
    {
        using receiver_concept = ex::receiver_t;

        holder* self_;

        void set_value() && noexcept
        {
            auto c = std::move(self_->c_);
            delete self_;
            c.resume();
        }

        template<class E>
        void set_error(E&&) && noexcept
        {
            refuse();
        }

        void set_stopped() && noexcept
        {
            refuse();
        }

        void refuse() noexcept
        {
            auto c = std::move(self_->c_);
            delete self_;
            c.reset();
        }
    };

    struct holder
    {
        using op_t = decltype(ex::connect(
            ex::schedule(std::declval<Sched>()),
            std::declval<resume_receiver>()));

        op_t op_;
        capy::work_item c_;

        holder(Sched s, capy::work_item&& c)
            : op_(ex::connect(
                  ex::schedule(std::move(s)),
                  resume_receiver{this}))
            , c_(std::move(c))
        {
        }
    };

public:
    explicit scheduler_executor(Sched sched)
        : sched_(std::move(sched))
    {
    }

    capy::execution_context& context() const noexcept
    {
        static capy::execution_context ctx;
        return ctx;
    }

    void on_work_started() const noexcept {}
    void on_work_finished() const noexcept {}

    bool operator==(scheduler_executor const& other) const noexcept
    {
        return sched_ == other.sched_;
    }

    void post(capy::work_item&& c) const
    {
        auto* p = new holder(sched_, std::move(c));
        ex::start(p->op_);
    }

    std::coroutine_handle<> dispatch(capy::coro_chain&& c) const
    {
        post(std::move(c));
        return std::noop_coroutine();
    }
};

// Detect direct context executor or scheduler providing get_context_executor.
template<class Env>
constexpr bool has_direct_context_executor_v =
    requires(Env const& e) { get_context_executor(e); };

template<class Env>
constexpr bool has_start_scheduler_context_executor_v =
    !has_direct_context_executor_v<Env> &&
    requires(Env const& e) {
        get_context_executor(ex::get_start_scheduler(e));
    };

template<class Env>
constexpr bool has_scheduler_context_executor_v =
    !has_direct_context_executor_v<Env> &&
    !has_start_scheduler_context_executor_v<Env> &&
    requires(Env const& e) {
        get_context_executor(ex::get_scheduler(e));
    };

template<class Env>
constexpr bool has_any_context_executor_v =
    has_direct_context_executor_v<Env> ||
    has_start_scheduler_context_executor_v<Env> ||
    has_scheduler_context_executor_v<Env>;

template<class Env>
constexpr bool has_foreign_start_scheduler_v =
    !has_any_context_executor_v<Env> &&
    requires(Env const& e) { ex::get_start_scheduler(e); };

template<class Env>
constexpr bool has_foreign_scheduler_v =
    !has_any_context_executor_v<Env> &&
    !has_foreign_start_scheduler_v<Env> &&
    requires(Env const& e) { ex::get_scheduler(e); };

template<class Env>
constexpr bool has_env_executor_or_scheduler_v =
    has_any_context_executor_v<Env> ||
    has_foreign_start_scheduler_v<Env> ||
    has_foreign_scheduler_v<Env>;

template<class Storage, bool Deferred>
struct resolve_aw_type
{
    using type = Storage;
};

template<class Storage>
struct resolve_aw_type<Storage, true>
{
    using type = std::invoke_result_t<Storage&>;
};

template<class Storage, class Receiver, bool RawResult = false, bool Deferred = false>
struct awaitable_op_state
    : capy::root_work_base<awaitable_op_state<Storage, Receiver, RawResult, Deferred>>
{
    using Aw = typename resolve_aw_type<Storage, Deferred>::type;
    using operation_state_concept = ex::operation_state_t;
    using result_type = capy::awaitable_result_t<Aw>;

    using env_type =
        decltype(ex::get_env(std::declval<Receiver const&>()));
    using stop_token_type = typename env_stop_token<env_type>::type;

    static constexpr bool token_passthrough =
        std::is_same_v<stop_token_type, std::stop_token>;
    static constexpr bool token_bridged =
        !token_passthrough &&
        ex::stoppable_token<stop_token_type> &&
        !ex::unstoppable_token<stop_token_type>;

    struct on_stop
    {
        std::stop_source& src;

        void operator()() const noexcept
        {
            src.request_stop();
        }
    };

    struct no_stop_callback {};

    static auto stop_cb_storage()
    {
        if constexpr (token_bridged)
            return std::type_identity<
                ex::stop_callback_for_t<stop_token_type, on_stop>>{};
        else
            return std::type_identity<no_stop_callback>{};
    }

    struct no_exec_storage {};

    static auto exec_storage()
    {
        if constexpr (has_direct_context_executor_v<env_type>)
            return std::type_identity<std::remove_cvref_t<decltype(
                get_context_executor(std::declval<env_type const&>()))>>{};
        else if constexpr (has_start_scheduler_context_executor_v<env_type>)
            return std::type_identity<std::remove_cvref_t<decltype(
                get_context_executor(
                    ex::get_start_scheduler(std::declval<env_type const&>())))>>{};
        else if constexpr (has_scheduler_context_executor_v<env_type>)
            return std::type_identity<std::remove_cvref_t<decltype(
                get_context_executor(
                    ex::get_scheduler(std::declval<env_type const&>())))>>{};
        else if constexpr (has_foreign_start_scheduler_v<env_type>)
            return std::type_identity<scheduler_executor<std::remove_cvref_t<
                decltype(ex::get_start_scheduler(std::declval<env_type const&>()))>>>{};
        else if constexpr (has_foreign_scheduler_v<env_type>)
            return std::type_identity<scheduler_executor<std::remove_cvref_t<
                decltype(ex::get_scheduler(std::declval<env_type const&>()))>>>{};
        else
            return std::type_identity<no_exec_storage>{};
    }

    struct no_factory {};

    // Declaration order ensures stop_cb_ unregisters before aw_ or stop_src_
    // are destroyed.
    std::stop_source stop_src_;
    std::optional<typename decltype(exec_storage())::type> owned_ex_;
    Receiver rcvr_;
    std::conditional_t<Deferred, std::optional<Storage>, no_factory> fn_;
    std::optional<Aw> aw_;
    std::optional<typename decltype(stop_cb_storage())::type> stop_cb_;

    static std::stop_source make_stop_source()
    {
        if constexpr (token_bridged)
            return std::stop_source();
        else
            return std::stop_source(std::nostopstate);
    }

    awaitable_op_state(Storage s, Receiver rcvr)
        requires (!Deferred)
        : stop_src_(make_stop_source())
        , rcvr_(std::move(rcvr))
        , aw_(std::in_place, std::move(s))
    {
    }

    awaitable_op_state(Storage fn, Receiver rcvr)
        requires Deferred
        : stop_src_(make_stop_source())
        , rcvr_(std::move(rcvr))
        , fn_(std::in_place, std::move(fn))
    {
    }

    awaitable_op_state(awaitable_op_state const&) = delete;
    awaitable_op_state(awaitable_op_state&&) = delete;
    awaitable_op_state& operator=(awaitable_op_state const&) = delete;
    awaitable_op_state& operator=(awaitable_op_state&&) = delete;

    void reset_awaitable() noexcept
    {
        aw_.reset();
        if constexpr (Deferred)
            fn_.reset();
    }

    // Held while the receiver runs. A coroutine the receiver starts must
    // not take its frame from this chain's allocator, which may be the
    // receiver's own and can be gone before the frame is. As with
    // capy::run_async, the receiver runs with no frame allocator. The
    // caller's comes back afterwards, since an in-place abandon runs on
    // the stack of whatever destroyed the chain.
    struct receiver_scope
    {
        std::pmr::memory_resource* saved =
            capy::get_current_frame_allocator();

        receiver_scope() noexcept
        {
            capy::set_current_frame_allocator(nullptr);
        }

        ~receiver_scope()
        {
            capy::set_current_frame_allocator(saved);
        }

        receiver_scope(receiver_scope const&) = delete;
        receiver_scope& operator=(receiver_scope const&) = delete;
    };

    void on_resume() noexcept
    {
        complete();
    }

    void on_abandon() noexcept
    {
        stop_cb_.reset();
        reset_awaitable();
        receiver_scope scope;
        ex::set_stopped(std::move(rcvr_));
    }

    static constexpr bool nothrow_resume =
        noexcept(std::declval<Aw&>().await_resume());

    void complete() noexcept
    {
        stop_cb_.reset();
        if constexpr (nothrow_resume)
        {
            do_complete();
        }
        else
        {
            try
            {
                do_complete();
            }
            catch(...)
            {
                reset_awaitable();
                receiver_scope scope;
                ex::set_error(std::move(rcvr_), std::current_exception());
            }
        }
    }

    void do_complete()
    {
        if constexpr (RawResult)
        {
            auto result = aw_->await_resume();
            reset_awaitable();
            receiver_scope scope;
            // Raw results must preserve both ec and payload even if stop raced.
            ex::set_value(std::move(rcvr_), std::move(result));
        }
        else if constexpr (std::is_void_v<result_type>)
        {
            aw_->await_resume();
            reset_awaitable();
            receiver_scope scope;
            if(this->env_.stop_token.stop_requested())
                ex::set_stopped(std::move(rcvr_));
            else
                ex::set_value(std::move(rcvr_));
        }
        else if constexpr (is_ec_outcome_v<result_type>)
        {
            auto result = aw_->await_resume();
            reset_awaitable();
            receiver_scope scope;
            std::error_code ec;
            if constexpr (std::is_same_v<result_type, std::error_code>)
                ec = result;
            else
                ec = get<0>(result);

            if(!ec)
                ex::set_value(std::move(rcvr_));
            else if(
                ec == capy::cond::canceled ||
                ec == std::errc::operation_canceled)
                ex::set_stopped(std::move(rcvr_));
            else
                ex::set_error(std::move(rcvr_), ec);
        }
        else
        {
            auto result = aw_->await_resume();
            reset_awaitable();
            receiver_scope scope;
            if(this->env_.stop_token.stop_requested())
                ex::set_stopped(std::move(rcvr_));
            else
                ex::set_value(std::move(rcvr_), std::move(result));
        }
    }

    void start() noexcept
    {
        if constexpr (!has_env_executor_or_scheduler_v<env_type>)
        {
            // Only instantiated for compile-time __receiver_archetype checks
            // inside generic adaptors such as exec::repeat_until before an
            // enclosing starts_on/connect environment supplies a scheduler.
            std::abort();
        }
        else
        {
            decltype(auto) renv = ex::get_env(rcvr_);

            capy::executor_ref io_ex = [&]() -> capy::executor_ref {
                if constexpr (has_direct_context_executor_v<env_type>)
                {
                    owned_ex_.emplace(get_context_executor(renv));
                    return capy::executor_ref(*owned_ex_);
                }
                else if constexpr (has_start_scheduler_context_executor_v<env_type>)
                {
                    owned_ex_.emplace(
                        get_context_executor(ex::get_start_scheduler(renv)));
                    return capy::executor_ref(*owned_ex_);
                }
                else if constexpr (has_scheduler_context_executor_v<env_type>)
                {
                    owned_ex_.emplace(
                        get_context_executor(ex::get_scheduler(renv)));
                    return capy::executor_ref(*owned_ex_);
                }
                else if constexpr (has_foreign_start_scheduler_v<env_type>)
                {
                    owned_ex_.emplace(ex::get_start_scheduler(renv));
                    return capy::executor_ref(*owned_ex_);
                }
                else
                {
                    owned_ex_.emplace(ex::get_scheduler(renv));
                    return capy::executor_ref(*owned_ex_);
                }
            }();

            std::stop_token st;
            if constexpr (token_passthrough)
            {
                st = renv.query(ex::get_stop_token_t{});
            }
            else if constexpr (token_bridged)
            {
                stop_cb_.emplace(
                    renv.query(ex::get_stop_token_t{}),
                    on_stop{stop_src_});
                st = stop_src_.get_token();
            }

            std::pmr::memory_resource* fa = nullptr;
            auto extract_mr = [&fa](auto const& alloc) noexcept {
                using A = std::decay_t<decltype(alloc)>;
                if constexpr (is_polymorphic_allocator<A>::value)
                    fa = alloc.resource();
                else if constexpr (
                    std::is_convertible_v<A, std::pmr::memory_resource*>)
                    fa = alloc;
            };
#if BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR
            if constexpr (requires { exec::get_frame_allocator(renv); })
                extract_mr(exec::get_frame_allocator(renv));
#endif
            if(!fa)
            {
                if constexpr (requires { ex::get_allocator(renv); })
                    extract_mr(ex::get_allocator(renv));
            }
            if(!fa)
                fa = io_ex.context().get_frame_allocator();

            auto h = this->bind_chain(io_ex, st, fa);

            struct tls_guard
            {
                std::pmr::memory_resource* saved =
                    capy::get_current_frame_allocator();
                ~tls_guard()
                {
                    capy::set_current_frame_allocator(saved);
                }
            } guard;
            capy::set_current_frame_allocator(fa);

            bool ready = false;
            std::coroutine_handle<> resumed = std::noop_coroutine();
            try
            {
                if constexpr (Deferred)
                    aw_.emplace((*fn_)());
                ready = aw_->await_ready();
                if(!ready)
                {
                    resumed =
                        capy::detail::call_await_suspend(&*aw_, h, &this->env_);
                }
            }
            catch(...)
            {
                stop_cb_.reset();
                reset_awaitable();
                receiver_scope scope;
                ex::set_error(std::move(rcvr_), std::current_exception());
                return;
            }

            if(ready)
            {
                complete();
                return;
            }
            if(resumed != std::noop_coroutine())
                resumed.resume();
        }
    }
};

} // namespace detail

template<class S>
concept AwaitableSender =
    capy::ContextAwaitable<S> &&
    ex::sender<S>;

template<class Derived>
struct awaitable_sender_base
{
    using sender_concept = ex::sender_t;

    template<class Sndr, class Env>
    static consteval auto get_completion_signatures() noexcept
    {
        return decltype(detail::make_sigs<Derived>()){};
    }

    template<class Receiver>
    auto connect(Receiver rcvr) &&
        -> detail::awaitable_op_state<Derived, Receiver>
    {
        return detail::awaitable_op_state<Derived, Receiver>(
            static_cast<Derived&&>(*this), std::move(rcvr));
    }

    template<class Receiver>
    auto connect(Receiver rcvr) const&
        -> detail::awaitable_op_state<Derived, Receiver>
    {
        return detail::awaitable_op_state<Derived, Receiver>(
            static_cast<Derived const&>(*this), std::move(rcvr));
    }
};

template<class CtxAw>
struct awaitable_sender
{
    using sender_concept = ex::sender_t;

    CtxAw aw_;

    template<class Sndr, class Env>
    static consteval auto get_completion_signatures() noexcept
    {
        return decltype(detail::make_sigs<CtxAw>()){};
    }

    template<class Receiver>
    auto connect(Receiver rcvr) &&
        -> detail::awaitable_op_state<CtxAw, Receiver>
    {
        return detail::awaitable_op_state<CtxAw, Receiver>(
            std::move(aw_), std::move(rcvr));
    }

    template<class Receiver>
    auto connect(Receiver rcvr) const&
        -> detail::awaitable_op_state<CtxAw, Receiver>
    {
        return detail::awaitable_op_state<CtxAw, Receiver>(
            aw_, std::move(rcvr));
    }
};

template<class CtxAw>
auto as_sender(CtxAw&& aw)
{
    using R = capy::awaitable_result_t<std::decay_t<CtxAw>>;
    static_assert(
        !detail::is_compound_ec_result_v<R>,
        "as_sender rejects (error_code, ...) awaitables to prevent silent "
        "data loss on partial success. Use async_read_some / async_write_some "
        "/ async_resolve, as_results_sender, or capy::task<std::error_code>.");
    return awaitable_sender<std::decay_t<CtxAw>>{
        std::forward<CtxAw>(aw)};
}

// Deferred awaitable factory: constructs the ContextAwaitable inside start()
// after the receiver environment's get_frame_allocator / get_allocator has been
// installed into TLS, so even the outermost capy::task coroutine frame
// allocates from that pmr resource rather than eagerly before write_env /
// connect runs.
template<class Fn>
struct deferred_awaitable_sender
{
    using sender_concept = ex::sender_t;

    using Aw = std::invoke_result_t<Fn&>;

    Fn fn_;

    template<class Sndr, class Env>
    static consteval auto get_completion_signatures() noexcept
    {
        constexpr bool fn_throws = !noexcept(std::declval<Fn&>()());
        return decltype(detail::make_sigs<Aw, fn_throws>()){};
    }

    template<class Receiver>
    auto connect(Receiver rcvr) &&
        -> detail::awaitable_op_state<Fn, Receiver, false, true>
    {
        return detail::awaitable_op_state<Fn, Receiver, false, true>(
            std::move(fn_), std::move(rcvr));
    }

    template<class Receiver>
    auto connect(Receiver rcvr) const&
        -> detail::awaitable_op_state<Fn, Receiver, false, true>
    {
        return detail::awaitable_op_state<Fn, Receiver, false, true>(
            fn_, std::move(rcvr));
    }
};

template<std::invocable Fn>
    requires capy::ContextAwaitable<std::invoke_result_t<std::decay_t<Fn>&>>
auto defer_awaitable(Fn&& fn)
{
    using Aw = std::invoke_result_t<std::decay_t<Fn>&>;
    using R = capy::awaitable_result_t<Aw>;
    static_assert(
        !detail::is_compound_ec_result_v<R>,
        "defer_awaitable rejects (error_code, ...) awaitables to prevent "
        "silent data loss on partial success.");
    return deferred_awaitable_sender<std::decay_t<Fn>>{
        std::forward<Fn>(fn)};
}

template<capy::ContextAwaitable A>
auto ensure_sender(A&& a)
{
    if constexpr (AwaitableSender<std::remove_cvref_t<A>>)
        return std::forward<A>(a);
    else
        return as_sender(std::forward<A>(a));
}

// Explicit value-channel sender: delivers compound capy::results<T...>
// intact on set_value(...) so caller decides how to inspect ec and payload.
template<class CtxAw>
struct results_awaitable_sender
{
    using sender_concept = ex::sender_t;

    using result_type = capy::awaitable_result_t<std::decay_t<CtxAw>>;

    CtxAw aw_;

    template<class Sndr, class Env>
    static consteval auto get_completion_signatures() noexcept
    {
        using A = std::decay_t<CtxAw>;
        constexpr bool nothrow_all =
            noexcept(std::declval<A&>().await_ready()) &&
            noexcept(capy::detail::call_await_suspend(
                std::declval<A*>(),
                std::coroutine_handle<>{},
                static_cast<capy::await_context const*>(nullptr))) &&
            noexcept(std::declval<A&>().await_resume());
        if constexpr (nothrow_all)
            return ex::completion_signatures<
                ex::set_value_t(result_type),
                ex::set_stopped_t()>{};
        else
            return ex::completion_signatures<
                ex::set_value_t(result_type),
                ex::set_error_t(std::exception_ptr),
                ex::set_stopped_t()>{};
    }

    template<class Receiver>
    auto connect(Receiver rcvr) &&
        -> detail::awaitable_op_state<CtxAw, Receiver, true>
    {
        return detail::awaitable_op_state<CtxAw, Receiver, true>(
            std::move(aw_), std::move(rcvr));
    }

    template<class Receiver>
    auto connect(Receiver rcvr) const&
        -> detail::awaitable_op_state<CtxAw, Receiver, true>
    {
        return detail::awaitable_op_state<CtxAw, Receiver, true>(
            aw_, std::move(rcvr));
    }
};

template<class CtxAw>
auto as_results_sender(CtxAw&& aw)
{
    return results_awaitable_sender<std::decay_t<CtxAw>>{
        std::forward<CtxAw>(aw)};
}

// ---------------------------------------------------------------------------
// Zero-coroutine-frame dual-protocol Corosio operation wrappers
// ---------------------------------------------------------------------------
// Wraps Corosio's awaitable structs directly without creating a capy::task
// frame: payload goes to caller-owned storage (*out_) before completion
// fires, while disposition routes cleanly across set_value() / set_error(ec)
// / set_stopped(). Satisfies both capy::ContextAwaitable and stdexec::sender.

template<capy::ContextAwaitable Aw, class OutPtr>
class out_awaitable : public awaitable_sender_base<out_awaitable<Aw, OutPtr>>
{
    Aw aw_;
    OutPtr out_;

public:
    out_awaitable(Aw aw, OutPtr out) noexcept
        : aw_(std::move(aw))
        , out_(out)
    {
    }

    bool await_ready() noexcept
    {
        return aw_.await_ready();
    }

    auto await_suspend(
        std::coroutine_handle<> h,
        capy::await_context const* env)
    {
        return aw_.await_suspend(h, env);
    }

    capy::results<> await_resume() noexcept(noexcept(aw_.await_resume()))
    {
        auto [ec, val] = aw_.await_resume();
        if(out_)
            *out_ = std::move(val);
        return {ec};
    }
};

template<class Socket, capy::MutableBufferSequence MB>
auto async_read_some(Socket& sock, MB const& buf, std::size_t* bytes_out)
{
    auto aw = sock.read_some(buf);
    return out_awaitable<decltype(aw), std::size_t*>(
        std::move(aw), bytes_out);
}

template<class Socket, capy::ConstBufferSequence CB>
auto async_write_some(Socket& sock, CB const& buf, std::size_t* bytes_out)
{
    auto aw = sock.write_some(buf);
    return out_awaitable<decltype(aw), std::size_t*>(
        std::move(aw), bytes_out);
}

inline auto async_resolve(
    corosio::resolver& r,
    std::string_view host,
    std::string_view service,
    std::vector<corosio::endpoint>* out)
{
    auto aw = r.resolve(host, service);
    return out_awaitable<decltype(aw), std::vector<corosio::endpoint>*>(
        std::move(aw), out);
}

template<class Socket, capy::MutableBufferSequence MB, class Rep, class Period>
auto async_read_some_for(
    Socket& sock,
    MB const& buf,
    std::size_t* bytes_out,
    std::chrono::duration<Rep, Period> dur)
{
    auto aw = corosio::timeout(sock.read_some(buf), dur);
    return out_awaitable<decltype(aw), std::size_t*>(
        std::move(aw), bytes_out);
}

inline auto async_connect(corosio::tcp_socket& sock, corosio::endpoint ep)
{
    return as_sender(sock.connect(ep));
}

template<class Rep, class Period>
auto async_connect_for(
    corosio::tcp_socket& sock,
    corosio::endpoint ep,
    std::chrono::duration<Rep, Period> dur)
{
    return as_sender(corosio::timeout(sock.connect(ep), dur));
}

inline auto async_accept(
    corosio::tcp_acceptor& acc, corosio::tcp_socket& peer)
{
    return as_sender(acc.accept(peer));
}

template<class Rep, class Period>
auto async_delay(std::chrono::duration<Rep, Period> dur)
{
    return as_sender(corosio::delay(dur));
}

// Write an entire contiguous buffer using exec::repeat_until + async_write_some
// with zero coroutine frames and zero heap allocations.
template<class Socket>
auto async_write(
    Socket& sock,
    capy::const_buffer buf,
    std::size_t* total_written_out = nullptr)
{
    struct write_state
    {
        Socket* sock;
        capy::const_buffer rem;
        std::size_t total_written = 0;
        std::size_t chunk_written = 0;
        std::size_t* out = nullptr;
    };

    write_state init{&sock, buf, 0, 0, total_written_out};

    return ex::let_value(
        ex::just(init),
        [](write_state& st) {
            if(st.out)
                *st.out = 0;
            return exec::repeat_until(
                ex::let_value(ex::just(), [&st]() {
                    return async_write_some(
                        *st.sock, st.rem, &st.chunk_written);
                })
                | ex::then([&st]() noexcept {
                    st.rem += st.chunk_written;
                    st.total_written += st.chunk_written;
                    if(st.out)
                        *st.out = st.total_written;
                    return st.rem.size() == 0;
                })
                | ex::let_error([&st](auto&& e) noexcept {
                    // Forward error while recording any bytes transferred
                    // in the final partial write.
                    if constexpr (std::is_same_v<
                                      std::decay_t<decltype(e)>,
                                      std::error_code>)
                    {
                        st.total_written += st.chunk_written;
                        if(st.out)
                            *st.out = st.total_written;
                    }
                    return ex::just_error(std::forward<decltype(e)>(e));
                }));
        });
}

// ---------------------------------------------------------------------------
// split_ec: route set_value(std::error_code) into set_value() / set_error(ec)
// ---------------------------------------------------------------------------

namespace detail {

template<class Sender>
struct split_ec_sender
{
    using sender_concept = ex::sender_t;

    Sender sndr_;

    template<class Self, class... Env>
    static consteval auto get_completion_signatures()
    {
        auto child = exec::get_child_completion_signatures<Self, Sender, Env...>();
        auto value_fn = []<class... Args>() {
            if constexpr (
                sizeof...(Args) == 1 &&
                (std::is_same_v<std::decay_t<Args>, std::error_code> && ...))
            {
                return ex::completion_signatures<
                    ex::set_value_t(),
                    ex::set_error_t(std::error_code),
                    ex::set_stopped_t()>{};
            }
            else
            {
                return ex::completion_signatures<ex::set_value_t(Args...)>{};
            }
        };
        return exec::transform_completion_signatures(child, value_fn);
    }

    template<class Receiver>
    struct ec_receiver
    {
        using receiver_concept = ex::receiver_t;

        Receiver rcvr_;

        decltype(auto) get_env() const noexcept
        {
            return ex::get_env(rcvr_);
        }

        void set_value(std::error_code ec) && noexcept
        {
            if(!ec)
                ex::set_value(std::move(rcvr_));
            else if(
                ec == capy::cond::canceled ||
                ec == std::errc::operation_canceled)
                ex::set_stopped(std::move(rcvr_));
            else
                ex::set_error(std::move(rcvr_), ec);
        }

        void set_value() && noexcept
        {
            ex::set_value(std::move(rcvr_));
        }

        template<class E>
        void set_error(E&& e) && noexcept
        {
            ex::set_error(std::move(rcvr_), std::forward<E>(e));
        }

        void set_stopped() && noexcept
        {
            ex::set_stopped(std::move(rcvr_));
        }
    };

    template<class Receiver>
    struct op_state
    {
        using operation_state_concept = ex::operation_state_t;

        using inner_op_t = decltype(ex::connect(
            std::declval<Sender>(),
            std::declval<ec_receiver<Receiver>>()));

        inner_op_t op_;

        op_state(Sender sndr, Receiver rcvr)
            : op_(ex::connect(
                  std::move(sndr),
                  ec_receiver<Receiver>{std::move(rcvr)}))
        {
        }

        op_state(op_state const&) = delete;
        op_state(op_state&&) = delete;
        op_state& operator=(op_state const&) = delete;
        op_state& operator=(op_state&&) = delete;

        void start() noexcept
        {
            ex::start(op_);
        }
    };

    template<class Receiver>
    auto connect(Receiver rcvr) && -> op_state<Receiver>
    {
        return op_state<Receiver>(std::move(sndr_), std::move(rcvr));
    }

    template<class Receiver>
    auto connect(Receiver rcvr) const& -> op_state<Receiver>
    {
        return op_state<Receiver>(sndr_, std::move(rcvr));
    }
};

} // namespace detail

template<class Sender>
auto split_ec(Sender&& sndr)
{
    return detail::split_ec_sender<std::decay_t<Sender>>{
        std::forward<Sender>(sndr)};
}

// ---------------------------------------------------------------------------
// await_sender: consume any std::execution sender inside a capy::task
// ---------------------------------------------------------------------------

namespace detail {

struct stopped_t {};
struct operation_cancelled {};

class executor_scheduler
{
    capy::executor_ref ex_{};

    template<class Receiver>
    struct schedule_op final : capy::work_node
    {
        using operation_state_concept = ex::operation_state_t;

        capy::executor_ref ex_;
        Receiver rcvr_;

        schedule_op(capy::executor_ref ex, Receiver rcvr) noexcept
            : capy::work_node{&do_resume, &do_destroy, nullptr}
            , ex_(ex)
            , rcvr_(std::move(rcvr))
        {
        }

        schedule_op(schedule_op const&) = delete;
        schedule_op& operator=(schedule_op const&) = delete;
        schedule_op(schedule_op&&) = delete;
        schedule_op& operator=(schedule_op&&) = delete;

        static void do_resume(capy::work_node* p) noexcept
        {
            auto* self = static_cast<schedule_op*>(p);
            auto st = ex::get_stop_token(ex::get_env(self->rcvr_));
            if constexpr (!ex::unstoppable_token<decltype(st)>)
            {
                if(st.stop_requested())
                {
                    ex::set_stopped(std::move(self->rcvr_));
                    return;
                }
            }
            ex::set_value(std::move(self->rcvr_));
        }

        static void do_destroy(capy::work_node* p) noexcept
        {
            auto* self = static_cast<schedule_op*>(p);
            ex::set_stopped(std::move(self->rcvr_));
        }

        void start() noexcept
        {
            auto st = ex::get_stop_token(ex::get_env(rcvr_));
            if constexpr (!ex::unstoppable_token<decltype(st)>)
            {
                if(st.stop_requested())
                {
                    ex::set_stopped(std::move(rcvr_));
                    return;
                }
            }

            capy::work_item w{this};
            try
            {
                ex_.post(std::move(w));
            }
            catch(...)
            {
                if(w)
                {
                    std::ignore = w.release();
                    ex::set_error(std::move(rcvr_), std::current_exception());
                }
            }
        }
    };

    struct schedule_sender
    {
        using sender_concept = ex::sender_t;

        capy::executor_ref ex_;

        struct env_t
        {
            capy::executor_ref ex_;

            auto query(
                ex::get_completion_scheduler_t<ex::set_value_t> const&)
                const noexcept -> executor_scheduler
            {
                return executor_scheduler{ex_};
            }
        };

        env_t get_env() const noexcept { return {ex_}; }

        template<class Sndr, class... Env>
        static consteval auto get_completion_signatures() noexcept
        {
            return ex::completion_signatures<
                ex::set_value_t(),
                ex::set_error_t(std::exception_ptr),
                ex::set_stopped_t()>{};
        }

        template<class Receiver>
        auto connect(Receiver rcvr) const noexcept
            -> schedule_op<Receiver>
        {
            return schedule_op<Receiver>{ex_, std::move(rcvr)};
        }
    };

public:
    using scheduler_concept = ex::scheduler_t;

    executor_scheduler() = default;

    explicit executor_scheduler(capy::executor_ref ex) noexcept
        : ex_(ex)
    {
    }

    schedule_sender schedule() const noexcept
    {
        return schedule_sender{ex_};
    }

    auto query(get_context_executor_t const&) const noexcept
        -> capy::executor_ref
    {
        return ex_;
    }

    bool operator==(executor_scheduler const&) const noexcept = default;
};

struct bridge_env
{
    executor_scheduler sched_{};
    std::stop_token st_{};
    std::pmr::memory_resource* fa_ = nullptr;

    auto query(ex::get_start_scheduler_t const&) const noexcept
        -> executor_scheduler
    {
        return sched_;
    }

    auto query(ex::get_scheduler_t const&) const noexcept
        -> executor_scheduler
    {
        return sched_;
    }

    auto query(get_context_executor_t const&) const noexcept
        -> capy::executor_ref
    {
        return sched_.query(get_context_executor);
    }

    auto query(ex::get_stop_token_t const&) const noexcept
        -> std::stop_token
    {
        return st_;
    }

#if BOOST_COROSIO_EXEC_HAS_FRAME_ALLOCATOR
    auto query(exec::get_frame_allocator_t const&) const noexcept
        -> std::pmr::polymorphic_allocator<std::byte>
    {
        return fa_
            ? std::pmr::polymorphic_allocator<std::byte>{fa_}
            : std::pmr::polymorphic_allocator<std::byte>{};
    }
#endif
};

template<class Sender>
using sender_single_value_t = ex::value_types_of_t<
    Sender,
    bridge_env,
    std::tuple,
    std::type_identity_t>;

template<class Sender>
struct has_error_code_completion
{
    template<class... Es>
    struct checker
    {
        static constexpr bool value =
            (std::is_same_v<Es, std::error_code> || ...);
    };

    static constexpr bool value =
        ex::error_types_of_t<Sender, bridge_env, checker>::value;
};

template<class Sender>
inline constexpr bool has_error_code_v =
    has_error_code_completion<Sender>::value;

template<class ValueTuple, bool HasEc>
using result_variant = std::conditional_t<
    HasEc,
    std::variant<
        std::monostate,
        ValueTuple,
        std::error_code,
        std::exception_ptr,
        stopped_t>,
    std::variant<
        std::monostate,
        ValueTuple,
        std::exception_ptr,
        stopped_t>>;

template<class ValueTuple, bool HasEc>
struct bridge_receiver
{
    using receiver_concept = ex::receiver_t;

    result_variant<ValueTuple, HasEc>* result_;
    capy::coro_chain* chain_;
    capy::await_context const* env_;
    std::atomic<bool>* done_;
    corosio::io_context* io_ctx_;

    auto get_env() const noexcept -> bridge_env
    {
        auto* fa = env_->frame_allocator;
        if(!fa)
            fa = env_->executor.context().get_frame_allocator();
        return {executor_scheduler{env_->executor}, env_->stop_token, fa};
    }

    void finish() noexcept
    {
        if(done_->exchange(true, std::memory_order_acq_rel))
        {
            auto ex = env_->executor;
            auto* ioc = io_ctx_;
            ex.post(std::move(*chain_));
            if(ioc)
                ioc->get_executor().on_work_finished();
        }
    }

    template<class... Args>
    void set_value(Args&&... args) && noexcept
    {
        try
        {
            result_->template emplace<1>(std::forward<Args>(args)...);
        }
        catch(...)
        {
            constexpr auto idx = HasEc ? 3 : 2;
            result_->template emplace<idx>(std::current_exception());
        }
        finish();
    }

    template<class E>
    void set_error(E&& e) && noexcept
    {
        if constexpr (HasEc && std::is_same_v<std::decay_t<E>, std::error_code>)
        {
            result_->template emplace<2>(std::forward<E>(e));
        }
        else if constexpr (std::is_same_v<std::decay_t<E>, std::exception_ptr>)
        {
            constexpr auto idx = HasEc ? 3 : 2;
            result_->template emplace<idx>(std::forward<E>(e));
        }
        else
        {
            constexpr auto idx = HasEc ? 3 : 2;
            result_->template emplace<idx>(
                std::make_exception_ptr(std::forward<E>(e)));
        }
        finish();
    }

    void set_stopped() && noexcept
    {
        constexpr auto idx = HasEc ? 4 : 3;
        result_->template emplace<idx>(stopped_t{});
        finish();
    }
};

} // namespace detail

template<class Sender>
struct [[nodiscard]] sender_awaitable
{
    static constexpr bool has_ec = detail::has_error_code_v<Sender>;

    using value_tuple = detail::sender_single_value_t<Sender>;
    using variant_type = detail::result_variant<value_tuple, has_ec>;
    using receiver_type = detail::bridge_receiver<value_tuple, has_ec>;
    using op_state_type = decltype(ex::connect(
        std::declval<Sender>(),
        std::declval<receiver_type>()));

    Sender sndr_;
    variant_type result_{};
    capy::coro_chain chain_{};
    std::atomic<bool> done_{false};
    alignas(op_state_type) unsigned char op_buf_[sizeof(op_state_type)];
    bool op_constructed_ = false;

    explicit sender_awaitable(Sender sndr)
        : sndr_(std::move(sndr))
    {
    }

    sender_awaitable(sender_awaitable&& o) noexcept(
        std::is_nothrow_move_constructible_v<Sender>)
        : sndr_(std::move(o.sndr_))
    {
    }

    sender_awaitable(sender_awaitable const&) = delete;
    sender_awaitable& operator=(sender_awaitable const&) = delete;
    sender_awaitable& operator=(sender_awaitable&&) = delete;

    ~sender_awaitable()
    {
        if(op_constructed_)
            std::launder(
                reinterpret_cast<op_state_type*>(op_buf_))->~op_state_type();
    }

    bool await_ready() const noexcept
    {
        return false;
    }

    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<> h,
        capy::await_context const* env)
    {
        chain_ = env->park(h);
        auto* ioc = env->executor.context().target<corosio::io_context>();
        if(ioc)
            ioc->get_executor().on_work_started();
        try
        {
            ::new (op_buf_) op_state_type(ex::connect(
                std::move(sndr_),
                receiver_type{&result_, &chain_, env, &done_, ioc}));
        }
        catch(...)
        {
            if(ioc)
                ioc->get_executor().on_work_finished();
            throw;
        }
        op_constructed_ = true;
        ex::start(*std::launder(reinterpret_cast<op_state_type*>(op_buf_)));

        if(done_.exchange(true, std::memory_order_acq_rel))
        {
            if(ioc)
                ioc->get_executor().on_work_finished();
            return env->executor.dispatch(std::move(chain_));
        }
        return std::noop_coroutine();
    }

    auto await_resume()
    {
        if constexpr (has_ec)
            return await_resume_ec();
        else
            return await_resume_no_ec();
    }

private:
    auto await_resume_ec()
    {
        if(result_.index() == 3)
            std::rethrow_exception(std::get<3>(result_));

        if constexpr (std::tuple_size_v<value_tuple> == 0)
        {
            if(result_.index() == 4)
                return capy::results<>{
                    capy::make_error_code(capy::error::canceled)};
            if(result_.index() == 2)
                return capy::results<>{std::get<2>(result_)};
            return capy::results<>{};
        }
        else if constexpr (std::tuple_size_v<value_tuple> == 1)
        {
            using T = std::tuple_element_t<0, value_tuple>;
            if(result_.index() == 4)
                return capy::results<T>{
                    capy::make_error_code(capy::error::canceled), T{}};
            if(result_.index() == 2)
                return capy::results<T>{std::get<2>(result_), T{}};
            return capy::results<T>{
                std::error_code{},
                std::get<0>(std::get<1>(std::move(result_)))};
        }
        else
        {
            if(result_.index() == 4)
                return capy::results<value_tuple>{
                    capy::make_error_code(capy::error::canceled),
                    value_tuple{}};
            if(result_.index() == 2)
                return capy::results<value_tuple>{
                    std::get<2>(result_), value_tuple{}};
            return capy::results<value_tuple>{
                std::error_code{},
                std::get<1>(std::move(result_))};
        }
    }

    auto await_resume_no_ec()
    {
        if(result_.index() == 2)
            std::rethrow_exception(std::get<2>(result_));
        if(result_.index() == 3)
            throw detail::operation_cancelled{};

        if constexpr (std::tuple_size_v<value_tuple> == 0)
            return;
        else if constexpr (std::tuple_size_v<value_tuple> == 1)
            return std::get<0>(std::get<1>(std::move(result_)));
        else
            return std::get<1>(std::move(result_));
    }
};

template<class Sender>
auto await_sender(Sender&& sndr)
{
    return sender_awaitable<std::decay_t<Sender>>(std::forward<Sender>(sndr));
}

// ---------------------------------------------------------------------------
// Single-thread outcome receiver + synchronous io_context runner
// ---------------------------------------------------------------------------

struct sender_outcome
{
    bool succeeded = false;
    bool stopped = false;
    std::error_code ec{};
    std::exception_ptr eptr{};

    bool has_error() const noexcept
    {
        return static_cast<bool>(ec) || static_cast<bool>(eptr);
    }
};

struct noop_done
{
    void operator()() const noexcept {}
};

template<class OnDone = noop_done, class StopToken = std::stop_token>
struct outcome_receiver
{
    using receiver_concept = ex::receiver_t;

    io_scheduler sched;
    StopToken st{};
    sender_outcome* out = nullptr;
    OnDone on_done{};

    struct env_t
    {
        io_scheduler sched;
        StopToken st;

        auto query(ex::get_start_scheduler_t const&) const noexcept
            -> io_scheduler { return sched; }
        auto query(ex::get_scheduler_t const&) const noexcept
            -> io_scheduler { return sched; }
        auto query(ex::get_stop_token_t const&) const noexcept
            -> StopToken { return st; }
    };

    env_t get_env() const noexcept { return {sched, st}; }

    void set_value() && noexcept
    {
        if(out)
            out->succeeded = true;
        on_done();
    }

    template<class E>
    void set_error(E&& e) && noexcept
    {
        if(out)
        {
            if constexpr (std::is_same_v<std::decay_t<E>, std::error_code>)
                out->ec = e;
            else if constexpr (std::is_same_v<std::decay_t<E>, std::exception_ptr>)
                out->eptr = std::move(e);
            else
                out->eptr = std::make_exception_ptr(std::forward<E>(e));
        }
        on_done();
    }

    void set_stopped() && noexcept
    {
        if(out)
            out->stopped = true;
        on_done();
    }
};

template<class StopToken, class OnDone>
outcome_receiver(io_scheduler, StopToken, sender_outcome*, OnDone)
    -> outcome_receiver<OnDone, StopToken>;

template<class OnDone = noop_done>
auto make_outcome_receiver(
    io_scheduler sched,
    sender_outcome* out,
    OnDone on_done = {})
{
    return outcome_receiver<OnDone, std::stop_token>{
        sched, std::stop_token{}, out, std::move(on_done)};
}

template<class StopToken, class OnDone = noop_done>
auto make_outcome_receiver(
    io_scheduler sched,
    StopToken st,
    sender_outcome* out,
    OnDone on_done = {})
{
    return outcome_receiver<OnDone, StopToken>{
        sched, std::move(st), out, std::move(on_done)};
}

template<class Sender, class StopToken = std::stop_token>
sender_outcome run_sender(
    corosio::io_context& ioc,
    Sender&& sndr,
    StopToken st = {})
{
    sender_outcome out;
    std::optional<capy::work_guard<corosio::io_context::executor_type>> wg(
        std::in_place, ioc.get_executor());
    auto op = ex::connect(
        ex::starts_on(io_scheduler{ioc}, std::forward<Sender>(sndr)),
        make_outcome_receiver(
            io_scheduler{ioc},
            std::move(st),
            &out,
            [&wg]() noexcept { wg.reset(); }));
    ex::start(op);
    ioc.run();
    return out;
}

// ---------------------------------------------------------------------------
// Dynamic structured scope backed by capy::root_work_base (zero trampoline frames)
// ---------------------------------------------------------------------------

class counting_scope
{
    std::atomic<std::size_t> count_{1}; // 1 token held for join()
    std::atomic<bool> spawned_{false};
    std::atomic<bool> has_ep_{false};
    std::atomic<bool> lost_{false};
    std::exception_ptr ep_;
    std::stop_source stop_;
    capy::coro_chain joiner_;

    template<capy::Executor Ex, capy::ContextRunnable Task>
    struct branch final : capy::root_work_base<branch<Ex, Task>>
    {
        counting_scope* scope_;
        std::pmr::memory_resource* mr_;
        Ex ex_;
        std::optional<Task> task_;

        branch(
            counting_scope* s,
            std::pmr::memory_resource* mr,
            Ex ex,
            Task t)
            : scope_(s)
            , mr_(mr)
            , ex_(std::move(ex))
            , task_(std::move(t))
        {
        }

        void start()
        {
            capy::executor_ref ex_ref(ex_);
            auto root_h = this->bind_chain(
                ex_ref, scope_->stop_.get_token(), mr_);
            auto task_h = task_->handle();
            task_h.promise().set_continuation(root_h);
            task_h.promise().set_environment(&this->env_);
            capy::coro_chain c = this->env_.park(task_h);
            try
            {
                ex_ref.post(std::move(c));
            }
            catch(...)
            {
                // If post() took ownership before throwing, ~coro_chain already
                // invoked branch::on_abandon() which destroyed *this and
                // decremented scope_->count_.
                if(c)
                {
                    std::ignore = c.release();
                    task_.reset();
                    auto* s = scope_;
                    std::pmr::polymorphic_allocator<>(mr_).delete_object(this);
                    s->count_.fetch_sub(1, std::memory_order_relaxed);
                }
                throw;
            }
        }

        void on_resume() noexcept
        {
            if(auto e = task_->handle().promise().exception())
                scope_->on_exception(std::move(e));
            finish(false);
        }

        void on_abandon() noexcept
        {
            task_.reset();
            finish(true);
        }

        void finish(bool abandoned) noexcept
        {
            auto* s = scope_;
            auto* mr = mr_;
            std::pmr::polymorphic_allocator<>(mr).delete_object(this);
            s->on_branch_done(abandoned);
        }
    };

    void on_exception(std::exception_ptr e) noexcept
    {
        if(!has_ep_.exchange(true, std::memory_order_acq_rel))
            ep_ = std::move(e);
        stop_.request_stop();
    }

    void on_branch_done(bool abandoned) noexcept
    {
        if(abandoned)
            lost_.store(true, std::memory_order_relaxed);
        if(count_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            auto j = std::move(joiner_);
            if(lost_.load(std::memory_order_relaxed))
                j.reset();
            else
                j.post();
        }
    }

public:
    counting_scope() = default;
    counting_scope(counting_scope const&) = delete;
    counting_scope& operator=(counting_scope const&) = delete;

    ~counting_scope()
    {
        if((spawned_.load(std::memory_order_acquire) &&
            count_.load(std::memory_order_acquire) != 0) || joiner_)
            std::terminate();
    }

    void request_stop() noexcept
    {
        stop_.request_stop();
    }

    std::stop_token get_stop_token() const noexcept
    {
        return stop_.get_token();
    }

    template<capy::Executor Ex, capy::ContextRunnable Task>
    void spawn(Ex ex, Task t)
    {
        auto* mr = capy::get_current_frame_allocator();
        if(!mr)
            mr = std::pmr::new_delete_resource();
        auto* b = std::pmr::polymorphic_allocator<>(mr)
            .template new_object<branch<Ex, Task>>(
                this, mr, std::move(ex), std::move(t));
        count_.fetch_add(1, std::memory_order_relaxed);
        b->start();
        spawned_.store(true, std::memory_order_release);
    }

    auto join() noexcept
    {
        struct awaiter
        {
            counting_scope* s_;

            bool await_ready() const noexcept
            {
                return false;
            }

            std::coroutine_handle<> await_suspend(
                std::coroutine_handle<> h,
                capy::await_context const* env) noexcept
            {
                s_->joiner_ = env->park(h);
                if(s_->count_.fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    auto j = std::move(s_->joiner_);
                    if(s_->lost_.load(std::memory_order_relaxed))
                    {
                        j.reset();
                        return std::noop_coroutine();
                    }
                    return j.release_handle();
                }
                return std::noop_coroutine();
            }

            void await_resume()
            {
                if(s_->ep_)
                    std::rethrow_exception(s_->ep_);
            }
        };
        return awaiter{this};
    }
};

} // namespace corosio_exec

#endif
