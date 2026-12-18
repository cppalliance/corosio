//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
// Copyright (c) 2026 Steve Gerbino
// Copyright (c) 2026 Michael Vandeberg
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_SIGNAL_SET_HPP
#define BOOST_COROSIO_SIGNAL_SET_HPP

#include <boost/corosio/detail/config.hpp>
#include <boost/corosio/io/io_signal_set.hpp>
#include <boost/capy/ex/execution_context.hpp>
#include <boost/capy/concept/executor.hpp>

#include <concepts>
#include <system_error>
#include <type_traits>

/*
    Signal Set Public API
    =====================

    This header provides the public interface for asynchronous signal handling.
    The implementation is split across platform-specific files:
      - posix/signals.cpp: Uses sigaction() for robust signal handling
      - iocp/signals.cpp: Uses C runtime signal() (Windows lacks sigaction)

    Key design decisions:

    1. Abstract flag values: The flags_t enum uses arbitrary bit positions
       (not SA_RESTART, etc.) to avoid including <signal.h> in public headers.
       The POSIX implementation maps these to actual SA_* constants internally.

    2. Flag conflict detection: When multiple signal_sets register for the
       same signal, they must use compatible flags. The first registration
       establishes the flags; subsequent registrations must match or use
       dont_care.

    3. Polymorphic implementation: implementation is an abstract base that
       platform-specific implementations (posix_signal, win_signal)
       derive from. This allows the public API to be platform-agnostic.

    4. The inline add(int) overload avoids a virtual call for the common case
       of adding signals without flags (delegates to add(int, none)).
*/

namespace boost::corosio {

/** Waits from a coroutine for one of a registered set of signals.

    This class provides the ability to perform an asynchronous wait
    for one or more signals to occur. The signal set registers for
    signals using sigaction() on POSIX systems or the C runtime
    signal() function on Windows.

    @par Thread Safety
    Distinct objects: Safe.@n
    Shared objects: Unsafe. One wait may be in flight at a time.
    Another, started before the first's caller resumed, completes
    immediately with `std::errc::operation_in_progress` and leaves the first
    undisturbed.

    @par Semantics
    Wraps platform signal handling (`sigaction` on POSIX, C runtime
    signal() on Windows). Operations dispatch to OS signal APIs
    via the `io_context` reactor. When the last set in the process
    lets go of a signal, its disposition is reset to `SIG_DFL`. It is
    not restored to whatever it was before the first registration.

    Signals reach the sets of every context in the process through
    one process-wide channel. Whichever context's thread drains it
    first completes the waits on the other contexts. With
    @ref locking_mode::unsafe that is a post from a foreign thread.
    If any context uses that tier, at most one context in the process
    may hold signal sets.

    A child created by `fork()` gets a channel of its own: signals
    sent to the child are not reported to the parent's sets. Wait
    for signals in the child on a context created after the fork;
    a context created before it shares kernel polling state with
    the parent.

    Registering a synchronous fault signal (SIGSEGV, SIGBUS, SIGILL,
    SIGFPE) does not survive the fault: the handler returns to the
    faulting instruction, which faults again.

    @par Supported Signals
    On Windows, the following signals are supported:
    SIGINT, SIGTERM, SIGABRT, SIGFPE, SIGILL, SIGSEGV, SIGBREAK.
    SIGINT and SIGBREAK come from console control events. The C
    runtime delivers them on a thread of its own rather than on the
    thread that was interrupted.

    @par Example
    @par !example wait_for_shutdown
*/
class BOOST_COROSIO_DECL signal_set : public io_signal_set
{
public:
    /** Flags for signal registration.

        These flags control the behavior of signal handling. Multiple
        flags can be combined using the bitwise OR operator.

        @note Flags only have effect on POSIX systems. On Windows,
        only `none` and `dont_care` are supported. Other flags return
        `operation_not_supported`.
    */
    enum flags_t : unsigned
    {
        /// Use existing flags if signal is already registered.
        /// When adding a signal that's already registered by another
        /// signal_set, this flag indicates acceptance of whatever
        /// flags were used for the existing registration.
        dont_care = 1u << 16,

        /// No special flags.
        none = 0,

        /// Restart interrupted system calls.
        /// Equivalent to SA_RESTART on POSIX systems.
        restart = 1u << 0,

        /// Don't generate SIGCHLD when children stop.
        /// Equivalent to SA_NOCLDSTOP on POSIX systems.
        no_child_stop = 1u << 1,

        /// Don't create zombie processes on child termination.
        /// Equivalent to SA_NOCLDWAIT on POSIX systems.
        no_child_wait = 1u << 2,

        /// Don't block the signal while its handler runs.
        /// Equivalent to SA_NODEFER on POSIX systems.
        no_defer = 1u << 3,

        /// Reset handler to SIG_DFL after one invocation.
        /// Equivalent to SA_RESETHAND on POSIX systems.
        reset_handler = 1u << 4
    };

    /// Combine two flag values.
    friend constexpr flags_t operator|(flags_t a, flags_t b) noexcept
    {
        return static_cast<flags_t>(
            static_cast<unsigned>(a) | static_cast<unsigned>(b));
    }

    /// Mask two flag values.
    friend constexpr flags_t operator&(flags_t a, flags_t b) noexcept
    {
        return static_cast<flags_t>(
            static_cast<unsigned>(a) & static_cast<unsigned>(b));
    }

    /// Compound assignment OR.
    friend constexpr flags_t& operator|=(flags_t& a, flags_t b) noexcept
    {
        return a = a | b;
    }

    /// Compound assignment AND.
    friend constexpr flags_t& operator&=(flags_t& a, flags_t b) noexcept
    {
        return a = a & b;
    }

    /// Bitwise NOT (complement).
    friend constexpr flags_t operator~(flags_t a) noexcept
    {
        return static_cast<flags_t>(~static_cast<unsigned>(a));
    }

    /** Define backend hooks for signal set operations.

        Platform backends derive from this to provide signal
        registration via `sigaction` (POSIX) or the C runtime
        signal() function (Windows).
    */
    struct implementation : io_signal_set::implementation
    {
        /** Register a signal with the given flags.

            @param signal_number The signal to register.
            @param flags Platform-specific signal handling flags.

            @return Error code on failure, empty on success.
        */
        virtual std::error_code add(int signal_number, flags_t flags) = 0;

        /** Unregister a signal.

            @param signal_number The signal to remove.

            @return Error code on failure, empty on success.
        */
        virtual std::error_code remove(int signal_number) = 0;

        /** Unregister all signals.

            @return Error code on failure, empty on success.
        */
        virtual std::error_code clear() = 0;
    };

    /** Destructor.

        Cancels any pending operations and releases signal resources.
    */
    ~signal_set() override;

    /** Construct an empty signal set.

        @param ctx The execution context that owns this signal set.
    */
    explicit signal_set(capy::execution_context& ctx);

    /** Construct a signal set with initial signals.

        For the non-throwing form, construct with the context alone,
        then call @ref add for each signal.

        @param ctx The execution context that owns this signal set.
        @param signal First signal number to add.
        @param signals Additional signal numbers to add.

        @throws std::system_error Thrown on failure.

        @see @ref add
    */
    template<std::convertible_to<int>... Signals>
    signal_set(capy::execution_context& ctx, int signal, Signals... signals)
        : signal_set(ctx)
    {
        auto check = [](std::error_code ec) {
            if (ec)
                throw std::system_error(ec);
        };
        check(add(signal));
        (check(add(signals)), ...);
    }

    /** Construct an empty signal set from an executor.

        The signal set is associated with the executor's context.

        @param ex The executor whose context owns this signal set.
    */
    template<class Ex>
        requires(!std::same_as<std::remove_cvref_t<Ex>, signal_set>) &&
        capy::Executor<Ex>
    explicit signal_set(Ex const& ex) : signal_set(ex.context())
    {
    }

    /** Construct a signal set with initial signals from an executor.

        The signal set is associated with the executor's context.
        For the non-throwing form, construct with the executor alone,
        then call @ref add for each signal.

        @param ex The executor whose context owns this signal set.
        @param signal First signal number to add.
        @param signals Additional signal numbers to add.

        @throws std::system_error Thrown on failure.

        @see @ref add
    */
    template<class Ex, std::convertible_to<int>... Signals>
        requires capy::Executor<Ex>
    signal_set(Ex const& ex, int signal, Signals... signals)
        : signal_set(ex.context(), signal, signals...)
    {
    }

    /** Move constructor.

        Transfers ownership of the signal set resources.

        @param other The signal set to move from.

        @pre No awaitables returned by @p other's methods exist.
        @pre The execution context associated with @p other must
            outlive this signal set.
    */
    signal_set(signal_set&& other) noexcept;

    /** Move assignment operator.

        Closes any existing signal set and transfers ownership.

        @param other The signal set to move from.

        @pre No awaitables returned by either `*this` or @p other's
            methods exist.
        @pre The execution context associated with @p other must
            outlive this signal set.

        @return Reference to this signal set.
    */
    signal_set& operator=(signal_set&& other) noexcept;

    /// Copy construction is disabled; the handle is uniquely owned.
    signal_set(signal_set const&) = delete;
    /// Copy assignment is disabled; the handle is uniquely owned.
    signal_set& operator=(signal_set const&) = delete;

    /** Add a signal to the signal set.

        This function adds the specified signal to the set with the
        specified flags. It has no effect if the signal is already
        in the set with the same flags.

        Another `signal_set` may already have registered the signal
        globally. If the flags then differ, an error is returned unless
        one of them has the `dont_care` flag.

        The first signal registration on an execution context installs
        the process signal-delivery pipe. If that installation fails,
        the error is returned. The next call retries it.

        @param signal_number The signal to be added to the set.
        @param flags The flags to apply when registering the signal.
            On POSIX systems, these map to sigaction() flags.
            On Windows, only `none` and `dont_care` are supported.
            Other flags cause `errc::operation_not_supported` to
            be returned.

        @return Success, or an error if the signal could not be added.
            Returns `errc::invalid_argument` if the signal is already
            registered with different flags.
    */
    [[nodiscard]] std::error_code add(int signal_number, flags_t flags);

    /** Add a signal to the signal set with default flags.

        This is equivalent to calling `add(signal_number, none)`.

        @param signal_number The signal to be added to the set.

        @return Success, or an error if the signal could not be added.
    */
    [[nodiscard]] std::error_code add(int signal_number)
    {
        return add(signal_number, none);
    }

    /** Remove a signal from the signal set.

        This function removes the specified signal from the set. It has
        no effect if the signal is not in the set.

        @param signal_number The signal to be removed from the set.

        @return Success, or an error if the signal could not be removed.
    */
    [[nodiscard]] std::error_code remove(int signal_number);

    /** Remove all signals from the signal set.

        This function removes all signals from the set. It has no effect
        if the set is already empty.

        @return Success, or an error if resetting any signal handler fails.
    */
    [[nodiscard]] std::error_code clear();

protected:
    /** Adopt an existing handle.

        @param h The handle the signal set takes ownership of.
    */
    explicit signal_set(handle h) noexcept : io_signal_set(std::move(h)) {}

private:
    void do_cancel() noexcept override;

    implementation& get() const noexcept
    {
        return *static_cast<implementation*>(h_.get());
    }
};

} // namespace boost::corosio

#endif
