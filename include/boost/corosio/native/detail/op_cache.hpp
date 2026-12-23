//
// Copyright (c) 2026 Steve Gerbino
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_NATIVE_DETAIL_OP_CACHE_HPP
#define BOOST_COROSIO_NATIVE_DETAIL_OP_CACHE_HPP

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace boost::corosio::detail {

/** A cache of operation records for one kind of operation.

    An I/O object that allows several operations of one kind in flight
    needs a record for each. The first record is embedded, so an object
    that never has more than one in flight never allocates. Further
    records are created when every record is in use and kept for
    reuse, so the cache grows to the most operations the object has
    had in flight and then stops allocating.

    @par Thread Safety
    Distinct objects: Safe.
    Shared objects: Unsafe. The owner serializes every call.

    @par Example
    @code
    op_cache<recv_op> recvs(*this);

    recv_op& op = recvs.acquire(*this);
    // ... start the operation; on completion, after the
    // results and the continuation are taken out of it:
    recvs.release(op);
    @endcode

    @tparam Op The operation record type.
*/
template<class Op>
class op_cache
{
    std::vector<std::unique_ptr<Op>> extra_;
    std::vector<Op*> free_;
    Op first_;
    bool first_free_ = true;

public:
    /** Construct the cache and its embedded record.

        @param args Arguments for the embedded record's constructor.
    */
    template<class... Args>
    explicit op_cache(Args&&... args) : first_(std::forward<Args>(args)...)
    {
    }

    op_cache(op_cache const&)            = delete;
    op_cache& operator=(op_cache const&) = delete;

    /** Take a record not in use.

        The embedded record is preferred. When every record is in use,
        a new one is constructed from @p args and kept. Starting an
        operation must not throw, so, as on every other path that
        starts one, running out of memory here terminates.

        @param args Arguments for a new record's constructor, used
            only when one is created.

        @return The record, now in use.
    */
    template<class... Args>
    Op& acquire(Args&&... args) noexcept
    {
        static_assert(std::is_nothrow_constructible_v<Op, Args&&...>);
        if (first_free_)
        {
            first_free_ = false;
            return first_;
        }
        if (!free_.empty())
        {
            Op* op = free_.back();
            free_.pop_back();
            return *op;
        }
        // Reserving the free list too keeps release() from allocating.
        extra_.reserve(extra_.size() + 1);
        free_.reserve(extra_.size() + 1);
        extra_.push_back(std::make_unique<Op>(std::forward<Args>(args)...));
        return *extra_.back();
    }

    /** Return a record to the cache.

        @pre @p op was returned by `acquire` on this cache and not
            released since.

        @param op The record, no longer in use.
    */
    void release(Op& op) noexcept
    {
        if (&op == &first_)
            first_free_ = true;
        else
            free_.push_back(&op);
    }

    /** Return every record to the cache.

        For an owner being recycled: a record whose caller was
        destroyed before taking its result is never released.

        @pre No record's operation is in flight.
    */
    void release_all() noexcept
    {
        first_free_ = true;
        // Within the capacity acquire() reserved; does not allocate.
        free_.clear();
        for (auto& op : extra_)
            free_.push_back(op.get());
    }

    /** Invoke @p fn on every record, in use or not.

        @param fn A callable taking `Op&`.
    */
    template<class Fn>
    void for_each(Fn fn)
    {
        fn(first_);
        for (auto& op : extra_)
            fn(*op);
    }

    /// Return the embedded record.
    Op& first() noexcept
    {
        return first_;
    }

    /// Return the number of records, in use or not.
    std::size_t size() const noexcept
    {
        return 1 + extra_.size();
    }

    /// Check whether no record is in use.
    bool idle() const noexcept
    {
        return first_free_ && free_.size() == extra_.size();
    }
};

} // namespace boost::corosio::detail

#endif // BOOST_COROSIO_NATIVE_DETAIL_OP_CACHE_HPP
