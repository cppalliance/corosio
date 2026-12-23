//
// Copyright (c) 2025 Vinnie Falco (vinnie.falco@gmail.com)
//
// Distributed under the Boost Software License, Version 1.0. (See accompanying
// file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
//
// Official repository: https://github.com/cppalliance/corosio
//

#ifndef BOOST_COROSIO_DETAIL_INTRUSIVE_HPP
#define BOOST_COROSIO_DETAIL_INTRUSIVE_HPP

namespace boost::corosio::detail {

/** An intrusive doubly linked list.

    This container provides O(1) push and pop operations for
    elements that derive from @ref node. Elements are not
    copied or moved; they are linked directly into the list.

    @tparam T The element type. Must derive from `intrusive_list<T>::node`.
*/
template<class T>
class intrusive_list
{
public:
    /** Base class for list elements.

        Derive from this class to make a type usable with
        @ref intrusive_list. The `next_` and `prev_` pointers
        are private and accessible only to the list.
    */
    class node
    {
        friend class intrusive_list;

    private:
        T* next_ = nullptr;
        T* prev_ = nullptr;
    };

private:
    T* head_ = nullptr;
    T* tail_ = nullptr;

public:
    intrusive_list() = default;

    intrusive_list(intrusive_list&& other) noexcept
        : head_(other.head_)
        , tail_(other.tail_)
    {
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

    intrusive_list(intrusive_list const&)            = delete;
    intrusive_list& operator=(intrusive_list const&) = delete;
    intrusive_list& operator=(intrusive_list&&)      = delete;

    bool empty() const noexcept
    {
        return head_ == nullptr;
    }

    /// Peek at the head element without removing it.
    T* front() const noexcept
    {
        return head_;
    }

    void push_front(T* w) noexcept
    {
        auto* n  = static_cast<node*>(w);
        n->prev_ = nullptr;
        n->next_ = head_;
        if (head_)
            static_cast<node*>(head_)->prev_ = w;
        else
            tail_ = w;
        head_ = w;
    }

    void push_back(T* w) noexcept
    {
        auto* n  = static_cast<node*>(w);
        n->next_ = nullptr;
        n->prev_ = tail_;
        if (tail_)
            static_cast<node*>(tail_)->next_ = w;
        else
            head_ = w;
        tail_ = w;
    }

    void splice_back(intrusive_list& other) noexcept
    {
        if (other.empty())
            return;
        if (tail_)
        {
            static_cast<node*>(tail_)->next_       = other.head_;
            static_cast<node*>(other.head_)->prev_ = tail_;
            tail_                                  = other.tail_;
        }
        else
        {
            head_ = other.head_;
            tail_ = other.tail_;
        }
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

    T* pop_front() noexcept
    {
        if (!head_)
            return nullptr;
        T* w  = head_;
        head_ = static_cast<node*>(head_)->next_;
        if (head_)
            static_cast<node*>(head_)->prev_ = nullptr;
        else
            tail_ = nullptr;
        // Defensive: clear stale linkage so remove() on a
        // popped node cannot corrupt the list.
        auto* n  = static_cast<node*>(w);
        n->next_ = nullptr;
        n->prev_ = nullptr;
        return w;
    }

    /** Unlink @p w if it is a member of this list.

        @pre @p w is either a genuine member of `*this` list, or is
        fully detached (not linked in *any* `intrusive_list<T>`,
        including a different instance over the same `T`). This is
        not a membership test: `T::node` holds one shared `next_`/
        `prev_` pair regardless of which list currently owns it, so a
        node actually linked in a different list looks "not detached"
        here and would be spliced out using *this* list's `head_`/
        `tail_` for the boundary cases — corrupting both lists. A
        caller that cannot rule that out needs its own bookkeeping
        (e.g. a flag for which list currently owns the node) before
        calling this.

        @return True if @p w was linked in and has now been removed;
        false if it was already detached (e.g. a reentrant call from
        a self-referential keepalive dropping during the same
        teardown that already popped it elsewhere). Callers that gate
        a one-time action (recycling, deleting) on actually having
        removed something rely on this to make that action idempotent.
    */
    bool remove(T* w) noexcept
    {
        auto* n = static_cast<node*>(w);
        // Already detached — nothing to do.
        if (!n->next_ && !n->prev_ && head_ != w && tail_ != w)
            return false;
        if (n->prev_)
            static_cast<node*>(n->prev_)->next_ = n->next_;
        else
            head_ = n->next_;
        if (n->next_)
            static_cast<node*>(n->next_)->prev_ = n->prev_;
        else
            tail_ = n->prev_;
        n->next_ = nullptr;
        n->prev_ = nullptr;
        return true;
    }

    /// Invoke @p f for each element in the list.
    template<class F>
    void for_each(F f)
    {
        for (T* p = head_; p; p = static_cast<node*>(p)->next_)
            f(p);
    }
};

/** An intrusive singly linked FIFO queue.

    This container provides O(1) push and pop operations for
    elements that derive from @ref node. Elements are not
    copied or moved; they are linked directly into the queue.

    Unlike @ref intrusive_list, this uses only a single `next_`
    pointer per node, saving memory at the cost of not supporting
    O(1) removal of arbitrary elements.

    @tparam T The element type. Must derive from `intrusive_queue<T>::node`.
*/
template<class T>
class intrusive_queue
{
public:
    /** Base class for queue elements.

        Derive from this class to make a type usable with
        @ref intrusive_queue. The `next_` pointer is private
        and accessible only to the queue.
    */
    class node
    {
        friend class intrusive_queue;

    private:
        T* next_ = nullptr;
    };

private:
    T* head_ = nullptr;
    T* tail_ = nullptr;

public:
    intrusive_queue() = default;

    intrusive_queue(intrusive_queue&& other) noexcept
        : head_(other.head_)
        , tail_(other.tail_)
    {
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

    intrusive_queue(intrusive_queue const&)            = delete;
    intrusive_queue& operator=(intrusive_queue const&) = delete;
    intrusive_queue& operator=(intrusive_queue&&)      = delete;

    bool empty() const noexcept
    {
        return head_ == nullptr;
    }

    void push(T* w) noexcept
    {
        w->next_ = nullptr;
        if (tail_)
            tail_->next_ = w;
        else
            head_ = w;
        tail_ = w;
    }

    void splice(intrusive_queue& other) noexcept
    {
        if (other.empty())
            return;
        if (tail_)
            tail_->next_ = other.head_;
        else
            head_ = other.head_;
        tail_       = other.tail_;
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

    T* pop() noexcept
    {
        if (!head_)
            return nullptr;
        T* w  = head_;
        head_ = head_->next_;
        if (!head_)
            tail_ = nullptr;
        // Defensive: clear stale linkage on popped node.
        w->next_ = nullptr;
        return w;
    }

    /// Peek at the head element without removing it.
    T* front() const noexcept
    {
        return head_;
    }

    /// Forget every element without touching them.
    void clear() noexcept
    {
        head_ = nullptr;
        tail_ = nullptr;
    }

    /** Check whether @p w is linked in this queue.

        @par Complexity
        Linear in the number of elements.
    */
    bool contains(T const* w) const noexcept
    {
        for (T const* p = head_; p; p = p->next_)
            if (p == w)
                return true;
        return false;
    }

    /** Unlink @p w if it is a member of this queue.

        @par Complexity
        Linear in the number of elements before @p w.

        @return True if @p w was found and removed.
    */
    bool remove(T* w) noexcept
    {
        T* prev = nullptr;
        for (T* p = head_; p; prev = p, p = p->next_)
        {
            if (p != w)
                continue;
            if (prev)
                prev->next_ = p->next_;
            else
                head_ = p->next_;
            if (tail_ == p)
                tail_ = prev;
            p->next_ = nullptr;
            return true;
        }
        return false;
    }
};

} // namespace boost::corosio::detail

#endif
