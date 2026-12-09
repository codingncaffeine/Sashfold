#pragma once

// The tree layout builds: boxes that are immutable once laid out and shared
// by reference, so a box kept from one layout (or from a measuring pass in
// this one) is reused by taking a reference, never by copying its subtree
// (as Blink shares its physical fragments). A parent holds each child as a
// link: the box and how far it has moved since it was laid out, so moving a
// box with everything in it changes one link. The tree readers get
// (`Fragment`) is made from this one when the layout is finished.

#include "layout/Layout.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

namespace sashfold::layout {

struct Box;

// Moves what a box holds of its own — its border box, lines, runs, picture,
// control, column rules — but not its children.
void shift_own(FragmentData& data, float dx, float dy);

// A child as its parent holds it. Reading through the link (`*`, `->`)
// always sees where the box stands now: a move not yet put on the box is
// put on it first, in place when this link is the box's only holder, else
// on a copy of the box's own data (its children stay shared, each taking
// the move into its own link).
class BoxLink {
public:
    BoxLink() = default;
    BoxLink(Box&& box); // NOLINT(google-explicit-constructor): a box goes in as its own link
    BoxLink(Box const& box); // NOLINT(google-explicit-constructor)
    BoxLink(std::shared_ptr<Box const> node, float dx, float dy)
        : m_node(std::move(node))
        , m_dx(dx)
        , m_dy(dy)
    {
    }

    Box const& operator*() const
    {
        settle();
        return *m_node;
    }
    Box const* operator->() const
    {
        settle();
        return m_node.get();
    }
    // The box, held by this link alone, to be changed.
    Box& edit();
    // Moves the box and everything in it.
    void shift(float dx, float dy)
    {
        m_dx += dx;
        m_dy += dy;
    }
    // The box as it was laid out, and the move not yet put on it: for a walk
    // that carries the moves down itself instead of settling each box.
    Box const& laid() const { return *m_node; }
    float dx() const { return m_dx; }
    float dy() const { return m_dy; }
    std::shared_ptr<Box const> const& shared() const
    {
        settle();
        return m_node;
    }

    // Gives the box up, with the move not yet put on it: the link is empty
    // afterwards.
    std::shared_ptr<Box const> release()
    {
        m_dx = 0;
        m_dy = 0;
        return std::move(m_node);
    }

private:
    void settle() const;

    mutable std::shared_ptr<Box const> m_node;
    mutable float m_dx = 0;
    mutable float m_dy = 0;
};

// A box's children. Reading gives the boxes as they stand now; changing one
// is said outright (`edit`), so that a box shared with a kept result is
// copied only when something really changes it.
class BoxList {
    using Links = std::vector<BoxLink>;

public:
    template <typename Base>
    class Iter {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = Box;
        using difference_type = std::ptrdiff_t;
        using pointer = Box const*;
        using reference = Box const&;
        Iter() = default;
        explicit Iter(Base it)
            : m_it(it)
        {
        }
        Box const& operator*() const { return **m_it; }
        Box const* operator->() const { return &**m_it; }
        Box const& operator[](difference_type n) const { return *m_it[n]; }
        Iter& operator++()
        {
            ++m_it;
            return *this;
        }
        Iter operator++(int)
        {
            Iter old = *this;
            ++m_it;
            return old;
        }
        Iter& operator--()
        {
            --m_it;
            return *this;
        }
        Iter operator--(int)
        {
            Iter old = *this;
            --m_it;
            return old;
        }
        Iter& operator+=(difference_type n)
        {
            m_it += n;
            return *this;
        }
        Iter& operator-=(difference_type n)
        {
            m_it -= n;
            return *this;
        }
        friend Iter operator+(Iter a, difference_type n) { return a += n; }
        friend Iter operator+(difference_type n, Iter a) { return a += n; }
        friend Iter operator-(Iter a, difference_type n) { return a -= n; }
        friend difference_type operator-(Iter const& a, Iter const& b) { return a.m_it - b.m_it; }
        friend bool operator==(Iter const& a, Iter const& b) { return a.m_it == b.m_it; }
        friend auto operator<=>(Iter const& a, Iter const& b) { return a.m_it <=> b.m_it; }
        Base base() const { return m_it; }

    private:
        Base m_it {};
    };
    using const_iterator = Iter<Links::const_iterator>;
    using iterator = const_iterator;
    using value_type = Box;
    using size_type = std::size_t;

    BoxList() = default;

    std::size_t size() const { return m_links.size(); }
    bool empty() const { return m_links.empty(); }
    void clear() { m_links.clear(); }
    void reserve(std::size_t n) { m_links.reserve(n); }
    Box const& operator[](std::size_t i) const { return *m_links[i]; }
    Box const& front() const { return *m_links.front(); }
    Box const& back() const { return *m_links.back(); }
    const_iterator begin() const { return const_iterator(m_links.cbegin()); }
    const_iterator end() const { return const_iterator(m_links.cend()); }
    std::reverse_iterator<const_iterator> rbegin() const { return std::reverse_iterator<const_iterator>(end()); }
    std::reverse_iterator<const_iterator> rend() const { return std::reverse_iterator<const_iterator>(begin()); }

    Box& edit(std::size_t i) { return m_links[i].edit(); }
    Box& edit_front() { return m_links.front().edit(); }
    Box& edit_back() { return m_links.back().edit(); }

    void push_back(BoxLink link) { m_links.push_back(std::move(link)); }
    template <typename... Args>
    BoxLink& emplace_back(Args&&... args) { return m_links.emplace_back(std::forward<Args>(args)...); }
    void pop_back() { m_links.pop_back(); }
    void resize(std::size_t n) { m_links.resize(n); }
    const_iterator erase(const_iterator at) { return const_iterator(m_links.erase(at.base())); }
    const_iterator erase(const_iterator from, const_iterator to) { return const_iterator(m_links.erase(from.base(), to.base())); }
    const_iterator insert(const_iterator at, BoxLink link) { return const_iterator(m_links.insert(at.base(), std::move(link))); }
    template <typename It>
    void insert(const_iterator at, It from, It to) { m_links.insert(at.base(), from, to); }

    // The links themselves: to move children, or to take them over whole.
    Links& links() { return m_links; }
    Links const& links() const { return m_links; }

private:
    Links m_links;
};

struct Box : FragmentData {
    BoxList children;
    // What content-visibility: hidden skipped (Fragment::skipped).
    BoxList skipped;
    // What the box and everything in it reads beyond the keys it is kept
    // by, once worked out (layout's heights_read): a box is not changed
    // once shared, and `edit` forgets it.
    static constexpr std::uint8_t reads_known = 0x80;
    mutable std::uint8_t reads = 0;
};

// Moves a box and everything in it: its own data, and each child by its link.
void shift_fragment(Box& box, float dx, float dy);

// The tree readers get, made from a finished box tree: each box where its
// links' moves put it. Boxes nothing else holds are moved out, not copied.
Fragment to_fragment(Box&& box);
Fragment to_fragment(Box const& box);

inline BoxLink::BoxLink(Box&& box)
    : m_node(std::make_shared<Box>(std::move(box)))
{
}
inline BoxLink::BoxLink(Box const& box)
    : m_node(std::make_shared<Box>(box))
{
}

// How many boxes were copied because a shared one was moved or changed: the
// census's count of what sharing still costs.
inline thread_local std::uint64_t t_boxes_copied = 0;

inline void BoxLink::settle() const
{
    if (m_dx == 0 && m_dy == 0)
        return;
    std::shared_ptr<Box> own;
    if (m_node.use_count() == 1) {
        // Every box is made mutable (make_shared<Box>) and only held as
        // const; this link is its only holder.
        own = std::const_pointer_cast<Box>(m_node);
    } else {
        ++t_boxes_copied;
        own = std::make_shared<Box>(*m_node);
    }
    shift_own(*own, m_dx, m_dy);
    for (BoxLink& child : own->children.links())
        child.shift(m_dx, m_dy);
    for (BoxLink& child : own->skipped.links())
        child.shift(m_dx, m_dy);
    m_dx = 0;
    m_dy = 0;
    m_node = std::move(own);
}

inline Box& BoxLink::edit()
{
    settle();
    if (m_node.use_count() != 1) {
        ++t_boxes_copied;
        m_node = std::make_shared<Box>(*m_node);
    }
    Box& box = const_cast<Box&>(*m_node);
    box.reads = 0;
    return box;
}

}
